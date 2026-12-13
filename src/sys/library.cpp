// SPDX-FileCopyrightText: Copyright 2026 Ridds (Satronho Emulation)
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sys/library.h"
#include "util/i18n.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <fstream>
#include <set>

#include "sys/systems.h"
#include "util/archive.h"
#include "util/log.h"

namespace Satronho {
namespace {

uint32_t Fnv(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Archivo o carpeta oculta (empieza por punto), como «.trashed-…» de la papelera de Android.
bool Hidden(const fs::path& p) {
    const auto name = p.filename().native();
    return !name.empty() && name[0] == '.';
}

// "Super Juego (USA) (Rev 1) [!]" -> título "Super Juego", etiquetas "USA", "Rev 1".
void SplitTitle(const std::string& name, std::string& title, std::vector<std::string>& tags) {
    title.clear();
    tags.clear();
    std::string cur;
    int depth = 0;
    char open = 0;
    for (char c : name) {
        if (depth == 0 && (c == '(' || c == '[')) {
            depth = 1;
            open = c;
            cur.clear();
        } else if (depth == 1 && ((open == '(' && c == ')') || (open == '[' && c == ']'))) {
            depth = 0;
            if (open == '(' && !cur.empty()) tags.push_back(cur);
        } else if (depth) {
            cur += c;
        } else {
            title += c;
        }
    }
    for (auto& c : title)
        if (c == '_') c = ' ';
    while (!title.empty() && title.back() == ' ') title.pop_back();
    while (!title.empty() && title.front() == ' ') title.erase(title.begin());
    // "Legend of Zelda, The" -> "The Legend of Zelda"
    for (const char* art : {", The", ", the", ", La", ", El", ", Los", ", Las"}) {
        const std::string a = art;
        if (title.size() > a.size() && title.compare(title.size() - a.size(), a.size(), a) == 0) {
            title = a.substr(2) + " " + title.substr(0, title.size() - a.size());
            break;
        }
    }
    if (title.empty()) title = name;
}

} // namespace

Library::~Library() {
    {
        std::lock_guard lock(mutex_);
        queued_ = false;
    }
    cancel_ = true; // al cerrar no se espera a que termine una búsqueda larga
    if (worker_.joinable()) worker_.join();
}

void Library::Load() {
    std::lock_guard lock(mutex_);
    meta_.Load(Paths::LibraryFile());
}

void Library::Save() {
    std::lock_guard lock(mutex_);
    meta_.Save(Paths::LibraryFile());
}

namespace {

// Busca un texto dentro de los primeros KB de un archivo.
bool FileHas(const fs::path& file, const std::string& needle, size_t limit = 256 * 1024) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::string buf(limit, '\0');
    in.read(buf.data(), static_cast<std::streamsize>(limit));
    buf.resize(static_cast<size_t>(in.gcount()));
    return buf.find(needle) != std::string::npos;
}

// Primer archivo de datos que nombra un .cue / .m3u / .ccd.
fs::path FirstTrack(const fs::path& file, const std::string& ext) {
    if (ext == "ccd") {
        fs::path img = file;
        img.replace_extension(".img");
        return img;
    }
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (ext == "m3u") {
            if (line.empty() || line[0] == '#') continue;
            const fs::path disc = file.parent_path() / Paths::FromUtf8(line);
            std::string e = Lower(Paths::ToUtf8(disc.extension()));
            if (!e.empty() && e[0] == '.') e.erase(0, 1);
            return e == "cue" || e == "ccd" ? FirstTrack(disc, e) : disc;
        }
        const size_t a = line.find('"'), b = line.rfind('"');
        if (Lower(line).find("file") != std::string::npos && a != std::string::npos && b > a)
            return file.parent_path() / Paths::FromUtf8(line.substr(a + 1, b - a - 1));
    }
    return {};
}

// Etiqueta de la primera pista de un .chd: «CHGD» (GD-ROM de Dreamcast), «CHT2»/«CHCD» (CD) o
// «DVD » (DVD: PS2 o PSP). Vacía si no se pudo leer.
std::string ChdTag(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    unsigned char h[64] = {};
    in.read(reinterpret_cast<char*>(h), sizeof h);
    if (in.gcount() < 56 || std::memcmp(h, "MComprHD", 8) != 0) return {};
    const unsigned version = (h[12] << 24) | (h[13] << 16) | (h[14] << 8) | h[15];
    uint64_t meta = 0;
    const int at = version >= 5 ? 48 : version >= 3 ? 36 : -1; // dónde dice el CHD que empiezan sus datos
    if (at < 0) return {};
    for (int i = 0; i < 8; ++i) meta = (meta << 8) | h[at + i];
    if (!meta) return {};
    in.seekg(static_cast<std::streamoff>(meta));
    char tag[4] = {};
    in.read(tag, 4);
    return in.gcount() == 4 ? std::string(tag, 4) : std::string();
}

// Mira la cabecera de una imagen de disco y dice de qué consola es: GameCube/Wii (sus números
// mágicos o los formatos comprimidos de Dolphin), PSP («PSP GAME» en el disco) o PS2 (su
// SYSTEM.CNF arranca con «BOOT2»; el de PS1 dice «BOOT»). Lee imágenes de 2048 bytes por sector
// (.iso) y pistas en bruto de 2352 (.bin). Devuelve el id o vacío si no lo reconoce.
std::string SniffDisc(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    unsigned char h[32] = {};
    in.read(reinterpret_cast<char*>(h), sizeof h);
    if (in.gcount() < 32) return {};
    auto be32 = [&](int at) { return (uint32_t(h[at]) << 24) | (uint32_t(h[at + 1]) << 16) | (uint32_t(h[at + 2]) << 8) | h[at + 3]; };
    if (be32(0x1C) == 0xC2339F3Du || be32(0x18) == 0x5D1C9EA3u) return "cubo"; // GameCube / Wii
    if (std::memcmp(h, "WBFS", 4) == 0 || std::memcmp(h, "RVZ\x01", 4) == 0 || std::memcmp(h, "WIA\x01", 4) == 0 ||
        (h[0] == 0x01 && h[1] == 0xC0 && h[2] == 0x0B && h[3] == 0xB1)) // GCZ
        return "cubo";
    // ¿Pista en bruto? (12 bytes de sincronía: 00 FF×10 00). Modo 1: datos desde el byte 16; modo 2: 24.
    const bool raw = h[0] == 0 && h[11] == 0 && std::all_of(h + 1, h + 11, [](unsigned char c) { return c == 0xFF; });
    const std::streamoff sector = raw ? 2352 : 2048, skip = raw ? (h[15] == 2 ? 24 : 16) : 0;
    auto read = [&](uint32_t lba, unsigned char* out, size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(lba) * sector + skip);
        in.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
        return static_cast<size_t>(in.gcount()) == n;
    };
    unsigned char pvd[2048];
    if (!read(16, pvd, sizeof pvd) || std::memcmp(pvd + 1, "CD001", 5) != 0) return {};
    const std::string sys_id(reinterpret_cast<char*>(pvd + 8), 32);
    if (sys_id.rfind("PSP GAME", 0) == 0) return "portatil";
    if (sys_id.rfind("PLAYSTATION", 0) != 0) return {};
    // Directorio raíz (registro en el byte 156 del descriptor): se busca SYSTEM.CNF.
    const uint8_t* root = pvd + 156;
    const uint32_t root_lba = root[2] | (root[3] << 8) | (root[4] << 16) | (uint32_t(root[5]) << 24);
    uint32_t root_len = root[10] | (root[11] << 8) | (root[12] << 16) | (uint32_t(root[13]) << 24);
    root_len = std::min<uint32_t>(root_len, 8 * 2048);
    for (uint32_t done = 0; done < root_len; done += 2048) {
        unsigned char dir[2048];
        if (!read(root_lba + done / 2048, dir, sizeof dir)) break;
        for (size_t p = 0; p + 33 < sizeof dir;) {
            const uint8_t len = dir[p];
            if (len == 0) break;
            const uint8_t nlen = dir[p + 32];
            if (p + 33 + nlen <= sizeof dir && nlen >= 10 && std::memcmp(dir + p + 33, "SYSTEM.CNF", 10) == 0) {
                const uint32_t lba = dir[p + 2] | (dir[p + 3] << 8) | (dir[p + 4] << 16) | (uint32_t(dir[p + 5]) << 24);
                unsigned char cnf[64] = {};
                if (!read(lba, cnf, sizeof cnf)) return {};
                const std::string text(reinterpret_cast<char*>(cnf), sizeof cnf);
                return text.find("BOOT2") != std::string::npos ? "cd2" : "cd";
            }
            p += len;
        }
    }
    return {};
}

// ¿El .pbp es un juego de PSP? Los de PS1 traen su disco adentro («PSISOIMG» / «PSTITLEIMG»).
bool PbpIsPsp(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    unsigned char h[40] = {};
    in.read(reinterpret_cast<char*>(h), sizeof h);
    if (in.gcount() < 40 || std::memcmp(h, "\0PBP", 4) != 0) return false;
    const uint32_t psar = h[36] | (h[37] << 8) | (h[38] << 16) | (static_cast<uint32_t>(h[39]) << 24);
    in.seekg(psar);
    char tag[10] = {};
    in.read(tag, 10);
    return !(std::memcmp(tag, "PSISOIMG", 8) == 0 || std::memcmp(tag, "PSTITLEIMG", 10) == 0);
}

// Formatos que solo usa Dolphin (GameCube y Wii).
bool IsCuboExt(const std::string& ext) {
    return ext == "gcm" || ext == "gcz" || ext == "rvz" || ext == "wbfs" || ext == "wia" || ext == "tgc" || ext == "dol" || ext == "wad";
}

// Para juegos de disco dentro de un .zip/.7z: solo se puede guiar por la extensión y el nombre.
const SystemDef* DiscSystemByName(const std::string& path_lower, const std::string& ext) {
    auto has = [&](std::initializer_list<const char*> words) {
        for (const char* w : words)
            if (path_lower.find(w) != std::string::npos) return true;
        return false;
    };
    if (IsCuboExt(ext) || has({"gamecube", "game cube", "nintendo wii", "/wii/", "/gc/", "/ngc/", "cubo"})) return SystemById("cubo");
    if (has({"ps2", "playstation 2", "cd2"}) || ext == "zso" || ext == "gz") return SystemById("cd2");
    if (ext == "ciso") return SystemById("cubo");
    if (ext == "gdi" || ext == "cdi" || has({"dreamcast", "sueño", "sueno", "/dc/"})) return SystemById("sueno");
    if (ext == "iso" || ext == "cso" || ext == "elf" || has({"psp", "portátil", "portatil"})) return SystemById("portatil");
    if (has({"saturn", "anillo", "/ss/"})) return SystemById("anillo");
    return SystemById("cd");
}

// PlayStation, PS2, Saturn, Dreamcast, PSP y GameCube/Wii comparten extensiones de disco: se
// mira el disco y, si no alcanza, la carpeta o el nombre.
const SystemDef* DiscSystem(const fs::path& file, const std::string& ext) {
    const SystemDef* cd = SystemById("cd");
    const SystemDef* cd2 = SystemById("cd2");
    const SystemDef* cubo = SystemById("cubo");
    const SystemDef* saturn = SystemById("anillo");
    const SystemDef* dc = SystemById("sueno");
    const SystemDef* psp = SystemById("portatil");
    const std::string p = Lower(Paths::ToUtf8(file));
    auto has = [&](std::initializer_list<const char*> words) {
        for (const char* w : words)
            if (p.find(w) != std::string::npos) return true;
        return false;
    };
    auto by_id = [](const std::string& id) { return id.empty() ? nullptr : SystemById(id); };
    const bool named_ps2 = has({"ps2", "playstation 2", "cd2"});
    const bool named_gc = has({"gamecube", "game cube", "nintendo wii", "/wii/", "\\wii\\", "/gc/", "\\gc\\", "/ngc/", "cubo"});
    const bool named_psp = has({"psp", "portátil", "portatil"});
    if (ext == "gdi" || ext == "cdi") return dc;
    if (IsCuboExt(ext)) return cubo;
    if (ext == "pbp") return psp && PbpIsPsp(file) ? psp : cd;
    if (ext == "iso" || ext == "elf" || ext == "prx" || ext == "cso" || ext == "zso" || ext == "ciso" || ext == "gz") {
        if (const SystemDef* s = ext == "iso" ? by_id(SniffDisc(file)) : nullptr) return s;
        if (cd2 && (named_ps2 || ext == "zso" || ext == "gz")) return cd2;
        if (cubo && (named_gc || ext == "ciso")) return cubo;
        return psp;
    }
    if (ext == "chd") {
        const std::string tag = ChdTag(file);
        if (dc && tag == "CHGD") return dc;
        // El resto de CHD va comprimido; se guía por el tipo (CD o DVD), la carpeta o el nombre.
        if (dc && has({"dreamcast", "sueño", "sueno", "/dc/", "\\dc\\"})) return dc;
        if (psp && named_psp) return psp;
        if (cd2 && (named_ps2 || tag == "DVD ")) return cd2;
        return saturn && has({"saturn", "anillo", "/ss/", "\\ss\\"}) ? saturn : cd;
    }
    const fs::path track = FirstTrack(file, ext);
    if (!track.empty()) {
        if (saturn && FileHas(track, "SEGA SEGASATURN", 64 * 1024)) return saturn;
        if (dc && FileHas(track, "SEGA SEGAKATANA", 64 * 1024)) return dc;
        if (const SystemDef* s = by_id(SniffDisc(track))) return s;
    }
    if (dc && has({"dreamcast", "sueño", "sueno"})) return dc;
    if (cd2 && named_ps2) return cd2;
    if (cubo && ext == "m3u" && named_gc) return cubo;
    return cd;
}

} // namespace

namespace {
std::string ExtOf(const std::string& name) {
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || name.find_first_of("/\\", dot) != std::string::npos) return "";
    return Lower(name.substr(dot + 1));
}

// Juegos de adentro de un .zip / .7z. Si hay un .cue (o .m3u), los .bin son sus pistas.
std::vector<std::string> ArchiveCandidates(const std::vector<Archive::Entry>& entries) {
    std::vector<std::string> discs, carts;
    bool has_sheet = false;
    for (const auto& e : entries) {
        const std::string x = ExtOf(e.name);
        if (x == "cue" || x == "m3u" || x == "ccd" || x == "gdi") has_sheet = true;
    }
    for (const auto& e : entries) {
        const std::string x = ExtOf(e.name);
        const SystemDef* sys = SystemForExtension(x);
        if (!sys) continue;
        if (x == "bin" && (has_sheet || e.size > 16u * 1024 * 1024)) continue;
        if (has_sheet && (x == "cue" || x == "ccd")) {
            // Con .m3u, los .cue son los discos que nombra.
            bool m3u = false;
            for (const auto& o : entries) m3u |= ExtOf(o.name) == "m3u";
            if (m3u) continue;
        }
        (sys->disc ? discs : carts).push_back(e.name);
    }
    std::vector<std::string> out = discs;
    out.insert(out.end(), carts.begin(), carts.end());
    std::sort(out.begin(), out.end());
    return out;
}
} // namespace

Game Library::MakeGameEntry(const fs::path& archive, const std::string& entry) {
    Game g = MakeGame(archive);
    if (!g.Archived() || g.entry == entry) return g;
    g.entry = entry;
    g.ext = ExtOf(entry);
    if (const SystemDef* sys = SystemForExtension(g.ext)) {
        if (sys->disc) sys = DiscSystemByName(Lower(Paths::ToUtf8(archive) + "/" + entry), g.ext);
        if (sys) g.system = sys->id;
    }
    return g;
}

Game Library::MakeGame(const fs::path& file) {
    Game g;
    g.path = file;
    g.path_utf8 = Paths::ToUtf8(file);
    SplitTitle(Paths::ToUtf8(file.stem()), g.title, g.tags);
    g.ext = Lower(Paths::ToUtf8(file.extension()));
    if (!g.ext.empty() && g.ext[0] == '.') g.ext.erase(0, 1);
    const SystemDef* sys = nullptr;
    if (Archive::IsArchive(g.ext)) {
        // .zip / .7z: se mira adentro sin descomprimir. El nombre del juego es el del archivo.
        std::vector<Archive::Entry> entries;
        if (Archive::List(file, entries)) g.choices = ArchiveCandidates(entries);
        if (!g.choices.empty()) {
            // Si el nombre de adentro coincide con el del archivo, ese va primero.
            const std::string stem = Lower(Paths::ToUtf8(file.stem()));
            g.entry = g.choices.front();
            for (const auto& c : g.choices) {
                std::string base = Lower(c.substr(c.find_last_of("/\\") == std::string::npos ? 0 : c.find_last_of("/\\") + 1));
                if (base.rfind(stem, 0) == 0) {
                    g.entry = c;
                    break;
                }
            }
            g.ext = ExtOf(g.entry);
            sys = SystemForExtension(g.ext);
            if (sys && sys->disc) sys = DiscSystemByName(Lower(Paths::ToUtf8(file) + "/" + g.entry), g.ext);
        }
        if (g.choices.size() <= 1) g.choices.clear();
    } else {
        sys = SystemForExtension(g.ext);
        if (sys && sys->disc) sys = DiscSystem(file, g.ext);
    }
    if (sys) g.system = sys->id;
    char hex[16];
    std::snprintf(hex, sizeof hex, "%08x", Fnv(Lower(Paths::StableId(file))));
    g.key = hex;
    std::snprintf(hex, sizeof hex, "%08x", Fnv(Lower(g.path_utf8)));
    g.legacy_key = hex;
    g.hue = Fnv(g.title) % 360;
    return g;
}

std::string Library::KeyFor(const fs::path& file) {
    char hex[16];
    std::snprintf(hex, sizeof hex, "%08x", Fnv(Lower(Paths::StableId(file))));
    return hex;
}

void Library::Rekey(const std::vector<std::pair<std::string, std::string>>& old_new) {
    {
        std::lock_guard lock(mutex_);
        for (const auto& [ok, nk] : old_new) {
            if (ok == nk) continue;
            // Todo lo del juego pasa a la clave nueva (favorito, tiempo, sesiones, nombre e ícono de
            // Switch, juego/actualización/DLC, ajustes del juego…), no solo una lista fija.
            const std::string from = ok + ".";
            std::vector<std::pair<std::string, std::string>> fields;
            for (auto it = meta_.Values().lower_bound(from); it != meta_.Values().end() && it->first.compare(0, from.size(), from) == 0; ++it)
                fields.push_back({it->first.substr(from.size()), it->second});
            for (const auto& [field, value] : fields) {
                const std::string to = nk + "." + field;
                // Si la clave nueva ya tenía datos (un NSZ que NX pasó a un NSP que ya existía), el
                // tiempo se suma y la última partida es la más reciente; lo demás pasa como estaba.
                if (field == "tiempo" && meta_.Values().count(to))
                    meta_.SetI64(to, meta_.GetI64(to, 0) + std::atoll(value.c_str()));
                else if (field == "ultima" && meta_.Values().count(to))
                    meta_.SetI64(to, std::max(meta_.GetI64(to, 0), static_cast<long long>(std::atoll(value.c_str()))));
                else
                    meta_.Set(to, value);
                meta_.Erase(from + field);
            }
            if (Game* g = Find(nk)) ApplyMeta(*g);
        }
    }
    Save();
}

bool Library::ApplyMeta(Game& g) {
    bool migrated = false;
    // Modo portátil: los datos viejos se guardaron con la ruta completa; se pasan a la clave nueva.
    if (g.legacy_key != g.key) {
        for (const char* field : {".favorito", ".tiempo", ".ultima", ".oculto"}) {
            const std::string nk = g.key + field, ok = g.legacy_key + field;
            if (!meta_.Values().count(nk) && meta_.Values().count(ok)) {
                meta_.Set(nk, meta_.Get(ok));
                migrated = true;
            }
        }
    }
    g.hidden = meta_.GetBool(g.key + ".oculto", false);
    g.favorite = meta_.GetBool(g.key + ".favorito", false);
    g.playtime_s = meta_.GetI64(g.key + ".tiempo", 0);
    g.last_played = meta_.GetI64(g.key + ".ultima", 0);
    return migrated;
}

void Library::Rescan(const std::vector<std::string>& folders) {
    {
        std::lock_guard lock(mutex_);
        queued_folders_ = folders;
        queued_ = true;
        cancel_ = false;
    }
    if (scanning_) return; // la búsqueda en curso toma la fila al terminar
    if (worker_.joinable()) worker_.join();
    scanning_ = true;
    worker_ = std::thread([this] { ScanLoop(); });
}

void Library::DropDiscParts(std::vector<Game>& found) {
    // Juegos en disco: los .bin que nombra un .cue y los discos que nombra un .m3u son partes
    // de un mismo juego, no juegos aparte (y un .bin de PlayStation no es de Mega).
    std::set<std::string> parts;
    for (const auto& g : found) {
        if (g.ext != "cue" && g.ext != "m3u") continue;
        std::ifstream in(g.path);
        std::string line;
        int lines = 0;
        while (std::getline(in, line) && ++lines < 400) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string name;
            if (g.ext == "cue") {
                const size_t a = line.find('"'), b = line.rfind('"');
                if (Lower(line).find("file") == std::string::npos || a == std::string::npos || b <= a) continue;
                name = line.substr(a + 1, b - a - 1);
            } else {
                if (line.empty() || line[0] == '#') continue;
                name = line;
            }
            std::error_code e2;
            const fs::path part = fs::weakly_canonical(g.path.parent_path() / Paths::FromUtf8(name), e2);
            if (!e2) parts.insert(Paths::ToUtf8(part));
        }
    }
    if (!parts.empty()) {
        found.erase(std::remove_if(found.begin(), found.end(),
                                   [&](const Game& g) {
                                       std::error_code e2;
                                       const fs::path p = fs::weakly_canonical(g.path, e2);
                                       return !e2 && parts.count(Paths::ToUtf8(p));
                                   }),
                    found.end());
    }
    // Un disco que ya se convirtió a .chd (mismo nombre, misma carpeta) no se muestra dos veces.
    found.erase(std::remove_if(found.begin(), found.end(),
                               [](const Game& g) {
                                   if (g.ext != "cue" || g.Archived()) return false;
                                   fs::path chd = g.path;
                                   chd.replace_extension(".chd");
                                   std::error_code e2;
                                   return fs::exists(chd, e2);
                               }),
                found.end());
}

void Library::ScanLoop() {
    std::vector<std::string> extensions = AllExtensions();
    extensions.push_back("zip");
    extensions.push_back("7z");
    for (;;) {
        std::vector<std::string> folders;
        {
            std::lock_guard lock(mutex_);
            if (!queued_) {
                // Se apaga dentro del candado: un Rescan que llegue ahora ve scanning_ en false
                // y arranca otro hilo después de esperar a este.
                scanning_ = false;
                return;
            }
            folders = queued_folders_;
            queued_ = false;
        }
        cancel_ = false;
        std::vector<Game> found;
        for (const auto& f : folders) {
            std::error_code ec;
            const fs::path root = Paths::ResolveFolder(f);
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end && !cancel_; it.increment(ec)) {
                if (it.depth() > 6) {
                    it.disable_recursion_pending();
                    continue;
                }
                // Lo oculto (nombre que empieza por punto) no es un juego: en Android, lo que se borra
                // queda en la papelera como «.trashed-…» en la misma carpeta hasta que se vacía, y
                // «.descomprimiendo» es la carpeta de paso al importar.
                if (Hidden(it->path())) {
                    if (it->is_directory(ec)) it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(ec)) continue;
                std::string ext = Lower(Paths::ToUtf8(it->path().extension()));
                if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
                if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end()) continue;
                // Un .bin de más de 16 MB es una pista de disco, no un cartucho de Mega.
                if (ext == "bin" && it->file_size(ec) > 16u * 1024 * 1024) continue;
                Game g = MakeGame(it->path());
                if (g.system.empty()) continue; // un .zip sin juegos adentro
                found.push_back(std::move(g));
                if (found.size() > 20000) break;
            }
        }
        if (cancel_) {
            // Cancelada: se queda la biblioteca anterior.
            Log::Info("Biblioteca: búsqueda cancelada");
            continue;
        }
        DropDiscParts(found);
        // Sin duplicados (la misma carpeta agregada dos veces).
        std::sort(found.begin(), found.end(), [](const Game& a, const Game& b) { return a.key < b.key; });
        found.erase(std::unique(found.begin(), found.end(), [](const Game& a, const Game& b) { return a.key == b.key; }), found.end());
        const size_t count = found.size();
        {
            std::lock_guard lock(mutex_);
            bool migrated = false;
            for (auto& g : found) migrated |= ApplyMeta(g);
            games_ = std::move(found);
            if (migrated) meta_.Save(Paths::LibraryFile());
        }
        Log::Info("Biblioteca: %zu juegos", count);
        changed_ = true;
    }
}

bool Library::TakeChanged() { return changed_.exchange(false); }

std::vector<Game> Library::SnapshotAll() const {
    std::lock_guard lock(mutex_);
    return games_;
}

std::vector<Game> Library::Snapshot() const {
    std::lock_guard lock(mutex_);
    // Juegos base de Switch presentes (su id de aplicación), para esconder sus actualizaciones y DLC.
    std::set<std::string> bases;
    for (const auto& g : games_)
        if (meta_.Get(g.key + ".ajuste.nx_tipo") == "base") bases.insert(meta_.Get(g.key + ".ajuste.nx_app"));
    if (bases.empty()) return games_;
    std::vector<Game> out;
    out.reserve(games_.size());
    for (const auto& g : games_) {
        const std::string tipo = meta_.Get(g.key + ".ajuste.nx_tipo");
        if ((tipo == "actualizacion" || tipo == "dlc") && bases.count(meta_.Get(g.key + ".ajuste.nx_app"))) continue;
        out.push_back(g);
    }
    return out;
}

std::vector<Game> Library::NxParts(const std::string& base_key) const {
    std::lock_guard lock(mutex_);
    std::vector<Game> out;
    const std::string app = meta_.Get(base_key + ".ajuste.nx_app");
    if (app.empty()) return out;
    for (const auto& g : games_) {
        if (g.key == base_key || meta_.Get(g.key + ".ajuste.nx_app") != app) continue;
        const std::string tipo = meta_.Get(g.key + ".ajuste.nx_tipo");
        if (tipo == "actualizacion" || tipo == "dlc") out.push_back(g);
    }
    // La actualización primero (NX toma la más nueva que encuentre).
    std::stable_sort(out.begin(), out.end(), [&](const Game& a, const Game& b) {
        return meta_.Get(a.key + ".ajuste.nx_tipo") == "actualizacion" && meta_.Get(b.key + ".ajuste.nx_tipo") != "actualizacion";
    });
    return out;
}

size_t Library::Count() const {
    std::lock_guard lock(mutex_);
    return games_.size();
}

Game* Library::Find(const std::string& key) {
    for (auto& g : games_)
        if (g.key == key) return &g;
    return nullptr;
}

std::string Library::GameOption(const std::string& key, const std::string& name) const {
    std::lock_guard lock(mutex_);
    return meta_.Get(key + ".ajuste." + name);
}

std::vector<std::pair<std::string, std::string>> Library::KeysWithOption(const std::string& name) const {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    const std::string tail = ".ajuste." + name;
    for (const auto& [k, v] : meta_.Values())
        if (k.size() > tail.size() && k.compare(k.size() - tail.size(), tail.size(), tail) == 0)
            out.push_back({k.substr(0, k.size() - tail.size()), v});
    return out;
}

void Library::SetGameOption(const std::string& key, const std::string& name, const std::string& value) {
    std::lock_guard lock(mutex_);
    if (value.empty()) meta_.Erase(key + ".ajuste." + name);
    else meta_.Set(key + ".ajuste." + name, value);
    meta_.Save(Paths::LibraryFile());
}

void Library::ToggleFavorite(const std::string& key) {
    std::lock_guard lock(mutex_);
    const bool fav = !meta_.GetBool(key + ".favorito", false);
    meta_.SetBool(key + ".favorito", fav);
    if (Game* g = Find(key)) g->favorite = fav;
    meta_.Save(Paths::LibraryFile());
}

void Library::SetHidden(const std::string& key, bool hidden) {
    std::lock_guard lock(mutex_);
    if (hidden) meta_.SetBool(key + ".oculto", true);
    else meta_.Erase(key + ".oculto");
    if (Game* g = Find(key)) g->hidden = hidden;
    meta_.Save(Paths::LibraryFile());
}

void Library::AddPlaytime(const std::string& key, long long seconds) {
    if (seconds <= 0) return;
    std::lock_guard lock(mutex_);
    const long long t = meta_.GetI64(key + ".tiempo", 0) + seconds;
    meta_.SetI64(key + ".tiempo", t);
    if (Game* g = Find(key)) g->playtime_s = t;
    meta_.Save(Paths::LibraryFile());
}

void Library::ResetPlaytime(const std::string& key) {
    std::lock_guard lock(mutex_);
    meta_.SetI64(key + ".tiempo", 0);
    if (Game* g = Find(key)) g->playtime_s = 0;
    meta_.Save(Paths::LibraryFile());
}

void Library::MarkPlayed(const std::string& key) {
    std::lock_guard lock(mutex_);
    const long long now = static_cast<long long>(std::time(nullptr));
    meta_.SetI64(key + ".ultima", now);
    if (Game* g = Find(key)) g->last_played = now;
    meta_.Save(Paths::LibraryFile());
}

// Textos de tiempo traducidos (los formatos son las claves de los idiomas).
namespace {
std::string TrFmt(const char* fmt, long long n) {
    char buf[128];
    std::snprintf(buf, sizeof buf, Tr(fmt), n);
    return buf;
}
} // namespace

std::string FormatPlaytime(long long s) {
    if (s < 60) return Tr(s <= 0 ? "Sin jugar" : "Menos de 1 min");
    const long long h = s / 3600, m = (s % 3600) / 60;
    if (h == 0) return TrFmt("%lld min", m);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%lld h %lld min", h, m);
    return buf;
}

std::string FormatLastPlayed(long long t) {
    if (t <= 0) return Tr("Nunca");
    const long long diff = static_cast<long long>(std::time(nullptr)) - t;
    if (diff < 120) return Tr("Hace un momento");
    if (diff < 3600) return TrFmt("Hace %lld min", diff / 60);
    if (diff < 86400) return TrFmt("Hace %lld h", diff / 3600);
    const long long d = diff / 86400;
    if (d == 1) return Tr("Ayer");
    if (d < 30) return TrFmt("Hace %lld días", d);
    if (d < 365) return d / 30 == 1 ? Tr(std::string("Hace 1 mes")) : TrFmt("Hace %lld meses", d / 30);
    return Tr("Hace más de un año");
}

} // namespace Satronho
