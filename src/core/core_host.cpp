// SPDX-FileCopyrightText: Copyright 2026 Ridds (Satronho Emulation)
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/core_host.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>

#include <SDL3/SDL.h>

#include "util/log.h"

namespace Satronho {

namespace {
CoreHost* g_host = nullptr;

constexpr unsigned Cmd(unsigned c) { return c & ~static_cast<unsigned>(RETRO_ENVIRONMENT_EXPERIMENTAL); }

bool ReadFile(const fs::path& file, std::vector<uint8_t>& out) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto size = in.tellg();
    if (size < 0) return false;
    out.resize(static_cast<size_t>(size));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), size));
}

bool WriteFileAtomic(const fs::path& file, const void* data, size_t size) {
    fs::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        // Hasta cerrar no se sabe si de verdad quedó en el disco: una partida pequeña espera en memoria y,
        // sin espacio, falla justo aquí. Si no quedó entera, la partida anterior no se toca.
        out.close();
        std::error_code e;
        if (!out || fs::file_size(tmp, e) != size || e) {
            fs::remove(tmp, e);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(file, ec);
        fs::rename(tmp, file, ec);
    }
    return !ec;
}

// Los núcleos escriben muchísimo (mGBA anota cada carga de estado). Se guarda solo lo útil:
// todo mientras se carga el juego, y después únicamente avisos y errores, sin repetirlos.
// Algunos núcleos (Mupen64Plus-Next, melonDS DS) escriben desde varios hilos a la vez.
std::mutex g_log_mutex;
bool g_verbose = false;
int g_core_lines = 0;
std::string g_last_line;
int g_repeat = 0;

void CoreLog(enum retro_log_level level, const char* fmt, ...) {
    if (level == RETRO_LOG_DEBUG) return;
    std::lock_guard lock(g_log_mutex);
    if (level == RETRO_LOG_INFO && !g_verbose) return;
    if (g_core_lines > 400) return;
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    size_t n = std::strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    if (g_last_line == buf) {
        if (++g_repeat > 2) return;
    } else {
        g_last_line = buf;
        g_repeat = 0;
    }
    ++g_core_lines;
    switch (level) {
    case RETRO_LOG_ERROR: Log::Error("[núcleo] %s", buf); break;
    case RETRO_LOG_WARN: Log::Warn("[núcleo] %s", buf); break;
    default: Log::Info("[núcleo] %s", buf); break;
    }
}
} // namespace

struct CoreCallbacks {
    static bool Env(unsigned cmd, void* data) { return g_host && g_host->Environment(cmd, data); }
    static bool SensorState(unsigned port, enum retro_sensor_action action, unsigned rate) {
        (void)port;
        (void)rate;
        // Acelerómetro y giroscopio sí (se simulan con el stick, teclas o el sensor del mando).
        return action == RETRO_SENSOR_ACCELEROMETER_ENABLE || action == RETRO_SENSOR_ACCELEROMETER_DISABLE ||
               action == RETRO_SENSOR_GYROSCOPE_ENABLE || action == RETRO_SENSOR_GYROSCOPE_DISABLE;
    }
    static float SensorInput(unsigned port, unsigned id) {
        if (!g_host || port != 0 || !g_host->on_sensor) return 0.0f;
        return g_host->on_sensor(id);
    }
    static void Video(const void* data, unsigned w, unsigned h, size_t pitch) {
        if (g_host) g_host->Video(data, w, h, pitch);
    }
    static void Sample(int16_t l, int16_t r) {
        if (g_host && g_host->audio_enabled && g_host->on_audio) {
            const int16_t s[2] = {l, r};
            g_host->on_audio(s, 1);
        }
    }
    static size_t Batch(const int16_t* data, size_t frames) {
        if (g_host && g_host->audio_enabled && g_host->on_audio) g_host->on_audio(data, frames);
        return frames;
    }
    static bool Rumble(unsigned port, enum retro_rumble_effect effect, uint16_t strength) {
        if (!g_host || port >= CoreHost::kPorts || effect > RETRO_RUMBLE_WEAK) return false;
        g_host->rumble[port][effect] = strength;
        return true;
    }
    static void Poll() {}
    static uintptr_t HwFramebuffer() { return g_host && g_host->hw_host ? g_host->hw_host->Framebuffer() : 0; }
    static retro_proc_address_t HwProc(const char* sym) { return g_host && g_host->hw_host ? g_host->hw_host->ProcAddress(sym) : nullptr; }
    static int16_t State(unsigned port, unsigned device, unsigned index, unsigned id) {
        if (!g_host || port >= CoreHost::kPorts) return 0;
        const PadState& pad = g_host->pads[port];
        switch (device & RETRO_DEVICE_MASK) {
        case RETRO_DEVICE_JOYPAD:
            if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return static_cast<int16_t>(pad.buttons);
            return id < 16 ? ((pad.buttons >> id) & 1) : 0;
        case RETRO_DEVICE_ANALOG:
            if (index < 2 && id < 2) return pad.analog[index][id];
            return 0;
        case RETRO_DEVICE_POINTER:
            if (index > 0) return 0;
            if (id == RETRO_DEVICE_ID_POINTER_X) return pad.pointer_x;
            if (id == RETRO_DEVICE_ID_POINTER_Y) return pad.pointer_y;
            if (id == RETRO_DEVICE_ID_POINTER_PRESSED) return pad.pointer_down ? 1 : 0;
            if (id == RETRO_DEVICE_ID_POINTER_COUNT) return pad.pointer_down ? 1 : 0;
            return 0;
        default:
            return 0;
        }
    }
};

CoreHost::CoreHost() { g_host = this; }

CoreHost::~CoreHost() {
    UnloadCore();
    if (g_host == this) g_host = nullptr;
}

template <typename T>
static bool Sym(void* lib, const char* name, T& out) {
    out = reinterpret_cast<T>(SDL_LoadFunction(static_cast<SDL_SharedObject*>(lib), name));
    return out != nullptr;
}

bool CoreHost::LoadCore(const fs::path& path, std::string* error) {
    UnloadCore();
    // Cada núcleo empieza con el formato de imagen por defecto de libretro. bsnes nunca lo
    // pide, así que si quedaba el de otro núcleo (XRGB8888 de Beetle PSX) la imagen salía con
    // colores rotos y a la mitad (build 8).
    pixel_format_ = PixelFormat::XRGB1555;
    frame_.clear();
    frame_w_ = frame_h_ = 0;
    geometry_changed_ = true;
    const std::string p = Paths::ToUtf8(path);
    lib_ = SDL_LoadObject(p.c_str());
    if (!lib_) {
        if (error) *error = std::string("No se pudo abrir el núcleo: ") + SDL_GetError();
        return false;
    }
    bool ok = true;
    ok &= Sym(lib_, "retro_init", retro_init_);
    ok &= Sym(lib_, "retro_deinit", retro_deinit_);
    ok &= Sym(lib_, "retro_api_version", retro_api_version_);
    ok &= Sym(lib_, "retro_get_system_info", retro_get_system_info_);
    ok &= Sym(lib_, "retro_get_system_av_info", retro_get_system_av_info_);
    ok &= Sym(lib_, "retro_set_environment", retro_set_environment_);
    ok &= Sym(lib_, "retro_set_video_refresh", retro_set_video_refresh_);
    ok &= Sym(lib_, "retro_set_audio_sample", retro_set_audio_sample_);
    ok &= Sym(lib_, "retro_set_audio_sample_batch", retro_set_audio_sample_batch_);
    ok &= Sym(lib_, "retro_set_input_poll", retro_set_input_poll_);
    ok &= Sym(lib_, "retro_set_input_state", retro_set_input_state_);
    ok &= Sym(lib_, "retro_set_controller_port_device", retro_set_controller_port_device_);
    ok &= Sym(lib_, "retro_reset", retro_reset_);
    ok &= Sym(lib_, "retro_run", retro_run_);
    ok &= Sym(lib_, "retro_serialize_size", retro_serialize_size_);
    ok &= Sym(lib_, "retro_serialize", retro_serialize_);
    ok &= Sym(lib_, "retro_unserialize", retro_unserialize_);
    ok &= Sym(lib_, "retro_load_game", retro_load_game_);
    ok &= Sym(lib_, "retro_unload_game", retro_unload_game_);
    ok &= Sym(lib_, "retro_get_memory_data", retro_get_memory_data_);
    ok &= Sym(lib_, "retro_get_memory_size", retro_get_memory_size_);
    if (!ok || retro_api_version_() != RETRO_API_VERSION) {
        if (error) *error = "El archivo no es un núcleo compatible.";
        SDL_UnloadObject(static_cast<SDL_SharedObject*>(lib_));
        lib_ = nullptr;
        return false;
    }

    system_dir_ = Paths::ToUtf8(Paths::System());
    if (save_path_.empty()) SetSaveDir(Paths::Saves());
    options_.clear();
    categories_.clear();

    g_verbose = true;
    g_core_lines = 0;
    retro_set_environment_(&CoreCallbacks::Env);
    retro_set_video_refresh_(&CoreCallbacks::Video);
    retro_set_audio_sample_(&CoreCallbacks::Sample);
    retro_set_audio_sample_batch_(&CoreCallbacks::Batch);
    retro_set_input_poll_(&CoreCallbacks::Poll);
    retro_set_input_state_(&CoreCallbacks::State);
    retro_init_();
    std::memset(&sys_info_, 0, sizeof sys_info_);
    retro_get_system_info_(&sys_info_);
    g_verbose = false;
    Log::Info("Núcleo cargado: %s %s (%s)", sys_info_.library_name ? sys_info_.library_name : "?",
              sys_info_.library_version ? sys_info_.library_version : "",
              sys_info_.valid_extensions ? sys_info_.valid_extensions : "");
    return true;
}

void CoreHost::UnloadCore() {
    if (!lib_) return;
    UnloadGame();
    retro_deinit_();
    SDL_UnloadObject(static_cast<SDL_SharedObject*>(lib_));
    lib_ = nullptr;
    controller_ports_ = 0;
    options_.clear();
    categories_.clear();
    disk_ = {};
    has_disk_ = false;
}

std::vector<std::string> CoreHost::Extensions() const {
    std::vector<std::string> out;
    if (!sys_info_.valid_extensions) return out;
    std::string cur;
    for (const char* c = sys_info_.valid_extensions;; ++c) {
        if (*c == '|' || *c == 0) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
            if (*c == 0) break;
        } else {
            cur += static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));
        }
    }
    return out;
}

bool CoreHost::LoadGame(const fs::path& rom, std::string* error, std::vector<uint8_t>* data) {
    if (!lib_) return false;
    UnloadGame();
    rom_data_.clear();
    if (data) {
        rom_data_.swap(*data);
    } else if (!sys_info_.need_fullpath && !ReadFile(rom, rom_data_)) {
        // Los núcleos de disco (need_fullpath) abren el archivo ellos mismos: no se lee entero.
        if (error) *error = "No se pudo leer el archivo del juego.";
        return false;
    }
    if (sys_info_.need_fullpath && !data && !fs::exists(rom)) {
        if (error) *error = "No se encontró el archivo del juego.";
        return false;
    }
    const std::string path_utf8 = Paths::ToUtf8(rom);
    retro_game_info info{};
    info.path = path_utf8.c_str();
    if (!sys_info_.need_fullpath || data) {
        info.data = rom_data_.data();
        info.size = rom_data_.size();
    }
    rom_path_ = rom;
    frame_.clear();
    frame_w_ = frame_h_ = 0;
    hw_requested_ = false;
    hw_active_ = false;
    hw_cb_ = {};
    g_verbose = true;
    bool loaded = retro_load_game_(&info);
    g_verbose = false;
    if (loaded && hw_requested_) {
        // El núcleo pidió la tarjeta gráfica: se crea el contexto y se le avisa (context_reset).
        retro_system_av_info av{};
        retro_get_system_av_info_(&av);
        if (hw_host && hw_host->Start(av)) {
            hw_active_ = true;
            HwEnter();
            if (hw_cb_.context_reset) hw_cb_.context_reset();
            HwLeave();
        } else {
            Log::Error("No se pudo preparar la tarjeta gráfica para este núcleo");
            retro_unload_game_();
            loaded = false;
            if (error) *error = "No se pudo preparar la tarjeta gráfica. Prueba con otro motor gráfico en Ajustes » Gráficos.";
            rom_path_.clear();
            return false;
        }
    }
    if (!loaded) {
        if (error) *error = "El núcleo no pudo abrir este juego. Puede que el archivo esté dañado o que su chip no sea compatible.";
        rom_path_.clear();
        return false;
    }
    game_loaded_ = true;
    std::memset(&av_info_, 0, sizeof av_info_);
    retro_get_system_av_info_(&av_info_);
    geometry_changed_ = true;
    ApplyPortDevices();
    LoadSram();
    Log::Info("Juego cargado: %s (%ux%u, %.4f fps, %.0f Hz)", path_utf8.c_str(), av_info_.geometry.base_width,
              av_info_.geometry.base_height, av_info_.timing.fps, av_info_.timing.sample_rate);
    return true;
}

void CoreHost::UnloadGame() {
    if (!game_loaded_) return;
    SaveSram();
    HwEnter();
    // Como RetroArch: primero se avisa que el contexto gráfico se va y después se descarga el juego.
    // Al revés, PPSSPP ya borró lo suyo en retro_unload_game y context_destroy lo usaba borrado
    // (la app se cerraba al volver a la biblioteca desde un juego de PSP).
    if (hw_active_ && hw_cb_.context_destroy) hw_cb_.context_destroy();
    retro_unload_game_();
    HwLeave();
    if (hw_active_ && hw_host) hw_host->Stop();
    hw_active_ = false;
    hw_requested_ = false;
    game_loaded_ = false;
    rom_path_.clear();
    rom_data_.clear();
    sram_snapshot_.clear();
    for (auto& p : pads) p = {};
    std::memset(rumble, 0, sizeof rumble);
}

void CoreHost::RunFrame() {
    if (!game_loaded_) return;
    const Uint64 t0 = SDL_GetPerformanceCounter();
    HwEnter();
    retro_run_();
    HwLeave();
    const Uint64 t1 = SDL_GetPerformanceCounter();
    last_run_ms = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
}

void CoreHost::Reset() {
    if (!game_loaded_) return;
    HwEnter();
    retro_reset_();
    HwLeave();
}

float CoreHost::AspectRatio() const {
    const auto& g = av_info_.geometry;
    if (g.aspect_ratio > 0.01f) return g.aspect_ratio;
    if (frame_h_) return static_cast<float>(frame_w_) / static_cast<float>(frame_h_);
    if (g.base_height) return static_cast<float>(g.base_width) / static_cast<float>(g.base_height);
    return 4.0f / 3.0f;
}

std::string CoreHost::GameKey() const { return Paths::SafeName(Paths::ToUtf8(rom_path_.stem())); }

// ---------------------------------------------------------------- estados y partidas

size_t CoreHost::StateSize() const {
    if (!game_loaded_) return 0;
    HwEnter();
    const size_t n = retro_serialize_size_();
    HwLeave();
    return n;
}

bool CoreHost::SaveState(std::vector<uint8_t>& out) const {
    const size_t size = StateSize();
    if (!size) return false;
    out.resize(size);
    HwEnter();
    const bool ok = retro_serialize_(out.data(), size);
    HwLeave();
    return ok;
}

bool CoreHost::LoadState(const std::vector<uint8_t>& in) {
    if (!game_loaded_ || in.empty()) return false;
    HwEnter();
    const bool ok = retro_unserialize_(in.data(), in.size());
    HwLeave();
    return ok;
}

bool CoreHost::SaveStateFile(const fs::path& file) const {
    std::vector<uint8_t> data;
    if (!SaveState(data)) return false;
    return WriteFileAtomic(file, data.data(), data.size());
}

bool CoreHost::LoadStateFile(const fs::path& file) {
    std::vector<uint8_t> data;
    if (!ReadFile(file, data)) return false;
    return LoadState(data);
}

void CoreHost::SetSaveDir(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    save_path_ = dir;
    // El texto queda guardado para siempre en el mapa: su c_str() no cambia aunque se pida otra carpeta.
    const std::string utf8 = Paths::ToUtf8(dir);
    auto it = save_dirs_.find(utf8);
    if (it == save_dirs_.end()) it = save_dirs_.emplace(utf8, utf8).first;
    save_dir_ = it->second;
}

fs::path CoreHost::SramPath() const { return save_path_ / (GameKey() + ".srm"); }

void CoreHost::LoadSram() {
    sram_backed_up_ = false;
    const size_t size = retro_get_memory_size_(RETRO_MEMORY_SAVE_RAM);
    void* mem = retro_get_memory_data_(RETRO_MEMORY_SAVE_RAM);
    if (!size || !mem) return;
    std::vector<uint8_t> data;
    // Hasta la build 10 todas las partidas iban sueltas en partidas/; si aún no hay una en la
    // carpeta de la consola, se toma la vieja (se copia al guardar, la original no se toca).
    const fs::path legacy = Paths::Saves() / (GameKey() + ".srm");
    bool loaded = ReadFile(SramPath(), data);
    // Solo si mide lo mismo: si no, es de otra consola con un juego del mismo nombre.
    if (!loaded && legacy != SramPath() && ReadFile(legacy, data)) {
        loaded = data.size() == size;
        if (loaded) Log::Info("Partida tomada de la carpeta anterior: %s", Paths::ToUtf8(legacy.filename()).c_str());
        else data.clear();
    }
    if (loaded) {
        std::memcpy(mem, data.data(), std::min(size, data.size()));
        Log::Info("Partida cargada (%zu bytes)", data.size());
    }
    sram_snapshot_.assign(static_cast<uint8_t*>(mem), static_cast<uint8_t*>(mem) + size);
}

bool CoreHost::SaveSram() {
    if (!game_loaded_) return true;
    const size_t size = retro_get_memory_size_(RETRO_MEMORY_SAVE_RAM);
    const auto* mem = static_cast<const uint8_t*>(retro_get_memory_data_(RETRO_MEMORY_SAVE_RAM));
    if (!size || !mem) return true;
    if (sram_snapshot_.size() == size && std::memcmp(sram_snapshot_.data(), mem, size) == 0) return true;
    // Antes de la primera escritura de cada sesión se guarda una copia de la partida anterior
    // (.srm.bak), por si el juego o el núcleo la dañan.
    if (!sram_backed_up_) {
        const fs::path cur = SramPath();
        std::vector<uint8_t> before;
        if (ReadFile(cur, before) && !before.empty()) {
            // Con el mismo cuidado que la partida: sin espacio, la copia anterior se queda como está.
            fs::path bak = cur;
            bak += ".bak";
            sram_backed_up_ = WriteFileAtomic(bak, before.data(), before.size());
        } else {
            sram_backed_up_ = true;
        }
    }
    if (WriteFileAtomic(SramPath(), mem, size)) {
        sram_snapshot_.assign(mem, mem + size);
        Log::Info("Partida guardada (%zu bytes)", size);
        return true;
    }
    Log::Warn("No se pudo guardar la partida (%zu bytes): ¿sin espacio?", size);
    return false;
}

// ---------------------------------------------------------------- imagen

void CoreHost::Video(const void* data, unsigned w, unsigned h, size_t pitch) {
    if (data == RETRO_HW_FRAME_BUFFER_VALID && w && h) {
        // Cuadro dibujado por la tarjeta gráfica: queda en la textura del contexto del núcleo.
        if (!video_enabled || !hw_host) return;
        if (w != frame_w_ || h != frame_h_) geometry_changed_ = true;
        frame_w_ = w;
        frame_h_ = h;
        frame_.clear();
        hw_host->Frame(w, h);
        ++frame_serial_;
        return;
    }
    if (!data || !w || !h) return; // cuadro repetido
    if (!video_enabled) return;
    const size_t bpp = pixel_format_ == PixelFormat::XRGB8888 ? 4 : 2;
    const size_t row = static_cast<size_t>(w) * bpp;
    if (w != frame_w_ || h != frame_h_) geometry_changed_ = true;
    frame_.resize(row * h);
    const auto* src = static_cast<const uint8_t*>(data);
    for (unsigned y = 0; y < h; ++y) std::memcpy(frame_.data() + y * row, src + y * pitch, row);
    frame_w_ = w;
    frame_h_ = h;
    frame_pitch_ = row;
    ++frame_serial_;
}

std::vector<uint8_t> CoreHost::FrameRGBA(unsigned* w, unsigned* h) const {
    std::vector<uint8_t> out;
    *w = frame_w_;
    *h = frame_h_;
    if (frame_.empty()) return out;
    out.resize(static_cast<size_t>(frame_w_) * frame_h_ * 4);
    for (unsigned y = 0; y < frame_h_; ++y) {
        const uint8_t* row = frame_.data() + y * frame_pitch_;
        uint8_t* dst = out.data() + static_cast<size_t>(y) * frame_w_ * 4;
        for (unsigned x = 0; x < frame_w_; ++x, dst += 4) {
            uint8_t r, g, b;
            if (pixel_format_ == PixelFormat::XRGB8888) {
                uint32_t p;
                std::memcpy(&p, row + x * 4, 4);
                r = (p >> 16) & 0xFF; g = (p >> 8) & 0xFF; b = p & 0xFF;
            } else {
                uint16_t p;
                std::memcpy(&p, row + x * 2, 2);
                if (pixel_format_ == PixelFormat::RGB565) {
                    r = static_cast<uint8_t>(((p >> 11) & 0x1F) * 255 / 31);
                    g = static_cast<uint8_t>(((p >> 5) & 0x3F) * 255 / 63);
                    b = static_cast<uint8_t>((p & 0x1F) * 255 / 31);
                } else {
                    r = static_cast<uint8_t>(((p >> 10) & 0x1F) * 255 / 31);
                    g = static_cast<uint8_t>(((p >> 5) & 0x1F) * 255 / 31);
                    b = static_cast<uint8_t>((p & 0x1F) * 255 / 31);
                }
            }
            dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 255;
        }
    }
    return out;
}

// ---------------------------------------------------------------- opciones

void CoreHost::SetOption(const std::string& key, const std::string& value) {
    for (auto& o : options_) {
        if (o.key == key && o.current != value) {
            o.current = value;
            options_updated_ = true;
        }
    }
}

void ResetToCoreDefaults(std::vector<CoreOption>& opts) {
    for (auto& o : opts) {
        o.def = o.core_def;
        o.current = o.core_def;
    }
}

bool OverrideDefault(std::vector<CoreOption>& opts, const std::string& key, const std::string& value) {
    bool found = false;
    for (auto& o : opts) {
        if (o.key != key) continue;
        for (const auto& v : o.values) {
            if (v.value == value) {
                o.def = value;
                o.current = value;
                found = true;
            }
        }
    }
    return found;
}

void ApplySaved(std::vector<CoreOption>& opts, const std::function<std::string(const std::string&)>& lookup) {
    for (auto& o : opts) {
        const std::string v = lookup(o.key);
        if (v.empty()) continue;
        for (const auto& val : o.values) {
            if (val.value == v) {
                o.current = v;
                break;
            }
        }
    }
}

void CoreHost::SetCoreOptionsV1(const retro_core_option_definition* defs, const retro_core_option_definition* local) {
    options_.clear();
    auto find_local = [&](const char* key) -> const retro_core_option_definition* {
        for (auto* d = local; d && d->key; ++d)
            if (std::strcmp(d->key, key) == 0) return d;
        return nullptr;
    };
    for (; defs && defs->key; ++defs) {
        const auto* ld = find_local(defs->key);
        CoreOption o;
        o.key = defs->key;
        const char* desc = ld && ld->desc ? ld->desc : defs->desc;
        o.label = desc ? desc : defs->key;
        const char* info = ld && ld->info ? ld->info : defs->info;
        o.info = info ? info : "";
        for (const auto& v : defs->values) {
            if (!v.value) break;
            const char* label = v.label;
            if (ld) {
                for (const auto& lv : ld->values) {
                    if (!lv.value) break;
                    if (std::strcmp(lv.value, v.value) == 0 && lv.label) label = lv.label;
                }
            }
            o.values.push_back({v.value, label ? label : v.value});
        }
        o.def = defs->default_value ? defs->default_value : (o.values.empty() ? "" : o.values[0].value);
        o.core_def = o.def;
        o.current = o.def;
        options_.push_back(std::move(o));
    }
}

void CoreHost::SetCoreOptionsV2(const retro_core_options_v2* us, const retro_core_options_v2* local) {
    options_.clear();
    categories_.clear();
    if (!us) return;
    auto find_local_def = [&](const char* key) -> const retro_core_option_v2_definition* {
        if (!local || !local->definitions) return nullptr;
        for (auto* d = local->definitions; d->key; ++d)
            if (std::strcmp(d->key, key) == 0) return d;
        return nullptr;
    };
    auto find_local_cat = [&](const char* key) -> const retro_core_option_v2_category* {
        if (!local || !local->categories) return nullptr;
        for (auto* c = local->categories; c->key; ++c)
            if (std::strcmp(c->key, key) == 0) return c;
        return nullptr;
    };
    if (us->categories) {
        for (auto* c = us->categories; c->key; ++c) {
            const auto* lc = find_local_cat(c->key);
            const char* desc = lc && lc->desc ? lc->desc : c->desc;
            categories_.push_back({c->key, desc ? desc : c->key});
        }
    }
    for (auto* d = us->definitions; d && d->key; ++d) {
        const auto* ld = find_local_def(d->key);
        CoreOption o;
        o.key = d->key;
        const char* desc = ld && ld->desc ? ld->desc : (d->desc_categorized ? d->desc_categorized : d->desc);
        if (ld && ld->desc_categorized) desc = ld->desc_categorized;
        o.label = desc ? desc : d->key;
        const char* info = ld && ld->info ? ld->info : d->info;
        o.info = info ? info : "";
        o.category = d->category_key ? d->category_key : "";
        for (int i = 0; i < RETRO_NUM_CORE_OPTION_VALUES_MAX && d->values[i].value; ++i) {
            const char* label = d->values[i].label;
            if (ld) {
                for (int j = 0; j < RETRO_NUM_CORE_OPTION_VALUES_MAX && ld->values[j].value; ++j)
                    if (std::strcmp(ld->values[j].value, d->values[i].value) == 0 && ld->values[j].label)
                        label = ld->values[j].label;
            }
            o.values.push_back({d->values[i].value, label ? label : d->values[i].value});
        }
        o.def = d->default_value ? d->default_value : (o.values.empty() ? "" : o.values[0].value);
        o.core_def = o.def;
        o.current = o.def;
        options_.push_back(std::move(o));
    }
}

// ---------------------------------------------------------------- entorno

bool CoreHost::Environment(unsigned cmd, void* data) {
    // Órdenes que siempre traen un dato: si un núcleo manda uno vacío se rechaza la orden en vez de
    // leerlo y cerrar la app (build 31; el cierre de Mega venía de un dato vacío en los discos).
    if (!data) {
        switch (Cmd(cmd)) {
        case Cmd(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT):
        case Cmd(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME):
        case Cmd(RETRO_ENVIRONMENT_SET_GEOMETRY):
        case Cmd(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO):
        case Cmd(RETRO_ENVIRONMENT_SET_HW_RENDER):
        case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL):
        case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL):
        case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY):
        case Cmd(RETRO_ENVIRONMENT_SET_VARIABLE):
            Log::Warn("El núcleo mandó la orden %u sin dato: se ignora", cmd);
            return false;
        default: break;
        }
    }
    switch (Cmd(cmd)) {
    case Cmd(RETRO_ENVIRONMENT_GET_CAN_DUPE):
        *static_cast<bool*>(data) = true;
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT): {
        const auto fmt = *static_cast<const retro_pixel_format*>(data);
        if (fmt == RETRO_PIXEL_FORMAT_XRGB8888) pixel_format_ = PixelFormat::XRGB8888;
        else if (fmt == RETRO_PIXEL_FORMAT_RGB565) pixel_format_ = PixelFormat::RGB565;
        else if (fmt == RETRO_PIXEL_FORMAT_0RGB1555) pixel_format_ = PixelFormat::XRGB1555;
        else return false;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY):
        *static_cast<const char**>(data) = system_dir_.c_str();
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY):
        *static_cast<const char**>(data) = save_dir_.c_str();
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_LOG_INTERFACE):
        static_cast<retro_log_callback*>(data)->log = &CoreLog;
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_LANGUAGE):
        *static_cast<unsigned*>(data) = RETRO_LANGUAGE_SPANISH;
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS):
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION):
        *static_cast<unsigned*>(data) = 2;
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_VARIABLES): {
        options_.clear();
        for (auto* v = static_cast<const retro_variable*>(data); v && v->key; ++v) {
            CoreOption o;
            o.key = v->key;
            std::string spec = v->value ? v->value : "";
            const size_t semi = spec.find(';');
            o.label = semi == std::string::npos ? o.key : spec.substr(0, semi);
            std::string vals = semi == std::string::npos ? spec : spec.substr(semi + 1);
            size_t start = vals.find_first_not_of(' ');
            vals = start == std::string::npos ? "" : vals.substr(start);
            size_t pos = 0;
            while (pos <= vals.size()) {
                size_t bar = vals.find('|', pos);
                std::string item = vals.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
                if (!item.empty()) o.values.push_back({item, item});
                if (bar == std::string::npos) break;
                pos = bar + 1;
            }
            o.def = o.values.empty() ? "" : o.values[0].value;
            o.core_def = o.def;
            o.current = o.def;
            options_.push_back(std::move(o));
        }
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS):
        SetCoreOptionsV1(static_cast<const retro_core_option_definition*>(data), nullptr);
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL): {
        const auto* intl = static_cast<const retro_core_options_intl*>(data);
        SetCoreOptionsV1(intl->us, intl->local);
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2):
        SetCoreOptionsV2(static_cast<const retro_core_options_v2*>(data), nullptr);
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL): {
        const auto* intl = static_cast<const retro_core_options_v2_intl*>(data);
        SetCoreOptionsV2(intl->us, intl->local);
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY): {
        const auto* d = static_cast<const retro_core_option_display*>(data);
        if (!d || !d->key) return true;
        for (auto& o : options_)
            if (o.key == d->key) o.visible = d->visible;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK):
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_VARIABLE): {
        auto* var = static_cast<retro_variable*>(data);
        if (!var || !var->key) return false;
        for (const auto& o : options_) {
            if (o.key == var->key) {
                var->value = o.current.c_str();
                return true;
            }
        }
        var->value = nullptr;
        return false;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_VARIABLE): {
        const auto* var = static_cast<const retro_variable*>(data);
        if (!var) return true; // pregunta si se admite
        if (var->key && var->value) SetOption(var->key, var->value);
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE):
        *static_cast<bool*>(data) = options_updated_;
        options_updated_ = false;
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME):
        support_no_game_ = *static_cast<const bool*>(data);
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_GEOMETRY): {
        const auto* g = static_cast<const retro_game_geometry*>(data);
        av_info_.geometry.base_width = g->base_width;
        av_info_.geometry.base_height = g->base_height;
        av_info_.geometry.aspect_ratio = g->aspect_ratio;
        geometry_changed_ = true;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_HW_RENDER): {
        auto* cb = static_cast<retro_hw_render_callback*>(data);
        if (!hw_host) return false;
        if (!hw_host->Accept(cb)) {
            Log::Info("El núcleo pidió dibujo por tarjeta gráfica (tipo %u) y no se le dio", static_cast<unsigned>(cb->context_type));
            return false;
        }
        cb->get_current_framebuffer = &CoreCallbacks::HwFramebuffer;
        cb->get_proc_address = &CoreCallbacks::HwProc;
        hw_cb_ = *cb;
        hw_requested_ = true;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER):
        if (!hw_host) return false;
        *static_cast<unsigned*>(data) = hw_host->Preferred();
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE):
        return hw_host && hw_host->Interface(static_cast<const retro_hw_render_interface**>(data));
    case Cmd(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE):
        return hw_host && hw_host->Negotiation(static_cast<const retro_hw_render_context_negotiation_interface*>(data));
    case Cmd(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO): {
        const auto* av = static_cast<const retro_system_av_info*>(data);
        if (std::fabs(av->timing.sample_rate - av_info_.timing.sample_rate) > 0.5) audio_rate_changed_ = true;
        av_info_ = *av;
        geometry_changed_ = true;
        if (hw_active_ && hw_host) hw_host->Geometry(av_info_);
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE):
        static_cast<retro_rumble_interface*>(data)->set_rumble_state = &CoreCallbacks::Rumble;
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION):
        *static_cast<unsigned*>(data) = 1;
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_MESSAGE): {
        const auto* m = static_cast<const retro_message*>(data);
        if (m && m->msg && on_message) on_message(m->msg, static_cast<int>(m->frames * 1000 / 60));
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_MESSAGE_EXT): {
        const auto* m = static_cast<const retro_message_ext*>(data);
        if (!m || !m->msg) return true;
        // Los avisos en pantalla de cada cuadro (contadores, estado) se ignoran; solo pasan los
        // que el núcleo manda una vez.
        if (m->type == RETRO_MESSAGE_TYPE_STATUS) return true;
        if (on_message && m->target != RETRO_MESSAGE_TARGET_LOG) on_message(m->msg, static_cast<int>(m->duration));
        if (last_msg_ != m->msg) Log::Info("[núcleo] %s", m->msg);
        last_msg_ = m->msg;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE): {
        int flags = 0;
        if (video_enabled) flags |= 1;
        if (audio_enabled) flags |= 2;
        *static_cast<int*>(data) = flags;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_FASTFORWARDING):
        *static_cast<bool*>(data) = fast_forwarding;
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_TARGET_REFRESH_RATE):
        *static_cast<float*>(data) = target_refresh;
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE): {
        auto* si = static_cast<retro_sensor_interface*>(data);
        si->set_sensor_state = &CoreCallbacks::SensorState;
        si->get_sensor_input = &CoreCallbacks::SensorInput;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION):
        *static_cast<unsigned*>(data) = 1;
        return true;
    // Un núcleo puede mandar un dato vacío para decir «este juego no tiene discos» (Genesis Plus GX
    // lo hace con los cartuchos de Mega): se borra el cambio de disco en vez de leerlo.
    case Cmd(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE): {
        const auto* cb = static_cast<const retro_disk_control_callback*>(data);
        disk_ = {};
        has_disk_ = cb != nullptr;
        if (cb) std::memcpy(&disk_, cb, sizeof *cb); // los primeros campos son los mismos
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE):
        disk_ = {};
        has_disk_ = data != nullptr;
        if (data) disk_ = *static_cast<const retro_disk_control_ext_callback*>(data);
        return true;
    case Cmd(RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS):
        *static_cast<unsigned*>(data) = kPorts;
        return true;
    case Cmd(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO): {
        // Cuántos puertos tiene la consola (la lista termina en uno vacío).
        unsigned n = 0;
        for (auto* info = static_cast<const retro_controller_info*>(data); info && info[n].types; ++n) {}
        controller_ports_ = n;
        return true;
    }
    case Cmd(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL):
    case Cmd(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS):
    case Cmd(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO):
    case Cmd(RETRO_ENVIRONMENT_SET_MEMORY_MAPS):
    case Cmd(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS): // también SET_HW_SHARED_CONTEXT (44): se acepta
    case Cmd(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS):
    case Cmd(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE):
    case Cmd(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY):
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------- discos

unsigned CoreHost::DiskCount() const {
    return has_disk_ && game_loaded_ && disk_.get_num_images ? disk_.get_num_images() : 0;
}

int CoreHost::DiskIndex() const {
    return has_disk_ && game_loaded_ && disk_.get_image_index ? static_cast<int>(disk_.get_image_index()) : -1;
}

std::string CoreHost::DiskLabel(unsigned i) const {
    char buf[256] = {};
    if (has_disk_ && disk_.get_image_label && disk_.get_image_label(i, buf, sizeof buf) && buf[0]) return buf;
    return "Disco " + std::to_string(i + 1);
}

bool CoreHost::EjectDisk(bool open) {
    if (!has_disk_ || !game_loaded_ || !disk_.set_eject_state) return false;
    return disk_.set_eject_state(open);
}

bool CoreHost::InsertDisk(unsigned index) {
    if (!has_disk_ || !game_loaded_ || !disk_.set_image_index) return false;
    return disk_.set_image_index(index);
}

bool CoreHost::SetDisk(unsigned index) {
    if (!has_disk_ || !game_loaded_ || !disk_.set_eject_state || !disk_.set_image_index) return false;
    // Como en la consola: abrir la tapa, cambiar el disco y cerrarla.
    if (!disk_.set_eject_state(true)) return false;
    const bool ok = disk_.set_image_index(index);
    disk_.set_eject_state(false);
    return ok;
}

} // namespace Satronho
