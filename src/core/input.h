// SPDX-FileCopyrightText: Copyright 2026 Ridds (Satronho Emulation)
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <map>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "core/core_host.h"
#include "sys/systems.h"

namespace Satronho {

class Ini;

// Códigos de mando: 0..SDL_GAMEPAD_BUTTON_COUNT-1 son botones; los gatillos van aparte.
constexpr int kPadNone = -1;
constexpr int kPadLT = 200;
constexpr int kPadRT = 201;
// Direcciones de las palancas usadas como botones (p. ej. los C de la 64 en la palanca derecha):
// 202..205 palanca izquierda arriba/abajo/izquierda/derecha; 206..209 la derecha.
constexpr int kPadStick = 202;
constexpr int kPadStickEnd = 210;
inline bool IsStickCode(int c) { return c >= kPadStick && c < kPadStickEnd; }

// Asignación de una consola: tecla y botón de mando para cada botón del RetroPad.
struct Mapping {
    std::array<SDL_Scancode, 16> keys{};
    std::array<int, 16> pad{};
    Mapping() {
        keys.fill(SDL_SCANCODE_UNKNOWN);
        pad.fill(kPadNone);
    }
};

// Cada jugador recuerda SU mando por su identidad (GUID), no por la posición: si se desconecta
// el mando del jugador 1, el del jugador 2 sigue siendo del jugador 2.
struct PlayerConfig {
    bool keyboard = false;
    int pad = -1;              // posición actual del mando entre los conectados, -1 ninguno
    std::string guid;          // identidad del mando elegido ("" = por posición)
    int want_pos = -1;         // posición elegida (para mandos sin identidad guardada), -1 ninguno
    SDL_JoystickID bound = 0;  // mando conectado que tiene ahora
    bool Disconnected() const { return pad < 0 && !guid.empty(); }
};

// El orden importa: el número de cada atajo se guarda en satronho.ini (atajo.N). Los nuevos van al final.
enum class Hotkey { Menu, SaveState, LoadState, PrevSlot, NextSlot, FastForward, Rewind, Pause, Reset, Meter, Screenshot, Fullscreen, Screens, Count };

struct HotkeyDef {
    const char* name;
    bool hold; // se mantiene presionado (avance rápido, rebobinar)
};
const HotkeyDef& HotkeyInfo(Hotkey h);

enum class PadFamily { Xbox, PlayStation, Switch, Generic };

// Estilo de control (build 29): qué nombres y qué cara se ven. Original = los botones de la consola;
// Xbox = A/B/X/Y, LB/RB/LT/RT, View/Menu; PS5 = ✕○□△, L1/R1/L2/R2, Create/Options.
enum class PadStyle { Original = 0, Xbox = 1, PlayStation = 2 };
const char* PadStyleName(PadStyle s);

// Lo que aprendió la «prueba del control»: qué botón le dice a la app cada lugar de ESE control.
// Orden de los lugares: abajo, derecha, izquierda, arriba, hombro izquierdo, hombro derecho.
struct PadFix {
    std::array<int, 6> code{};
    PadFix();
    bool Identity() const;
};
constexpr int kTestSteps = 6;

class Input {
public:
    static constexpr int kPlayers = 8; // CoreHost::kPorts
    static constexpr const char* kDefaultProfile = "Predeterminado";

    void Init();
    void Shutdown();
    void Load(const Ini& ini);
    void Save(Ini& ini) const;

    void HandleEvent(const SDL_Event& e);
    void Update(CoreHost& core, const SystemDef& sys, bool keyboard_enabled);

    // Perfiles por consola.
    std::vector<std::string> Profiles(const std::string& sys) const;
    const std::string& PlayerProfile(int player, const SystemDef& sys);
    void SetPlayerProfile(int player, const SystemDef& sys, const std::string& name);
    Mapping& Edit(int player, const SystemDef& sys);
    bool NewProfile(const SystemDef& sys, const std::string& name, int copy_from_player);
    bool RenameProfile(const SystemDef& sys, const std::string& from, const std::string& to);
    void DeleteProfile(const SystemDef& sys, const std::string& name);
    // by_position = false (de fábrica): la A del mando es la A de la consola (por nombre).
    static Mapping DefaultMapping(const SystemDef& sys, bool keyboard_keys, bool by_position = false);
    void AutoMapPad(int player, const SystemDef& sys);

    // ---- Estilo de control (build 29)
    // El que se ve ahora para ese jugador: el del juego si tiene uno propio; si no, el que se eligió
    // para su mando; si no, el de la consola; si no, el que sugiere su mando.
    PadStyle StyleFor(int player, const SystemDef& sys) const;
    PadStyle SuggestedStyle(int slot) const;
    bool StyleChosen(const SystemDef& sys) const; // ¿la persona eligió uno para la consola?
    void SetStyle(int player, const SystemDef& sys, PadStyle s);
    PadFamily LabelFamily(int player, const SystemDef& sys) const; // con qué nombres se muestran los botones
    // Por nombre (de fábrica) o por posición.
    bool ByPosition(const SystemDef& sys) const;
    void SetByPosition(const SystemDef& sys, bool on);
    // Solo para este juego: el estilo, el modo y los botones se guardan aparte para ese juego.
    void SetGame(const std::string& key, const std::string& sys_id, const std::string& data);
    void ClearGame() { SetGame("", "", ""); }
    const std::string& GameKey() const { return game_.key; }
    bool GameOnly(const SystemDef& sys) const { return game_.active && game_.sys == sys.id; }
    bool HasGame(const SystemDef& sys) const { return !game_.key.empty() && game_.sys == sys.id; }
    void SetGameOnly(const SystemDef& sys, bool on);
    std::string GameData() const; // para biblioteca.ini (ajuste «controles»), vacío si no tiene
    // «Volver al original»: el juego vuelve a lo de la consola; la consola, a lo de fábrica.
    void ResetGame(const SystemDef& sys);
    void ResetConsole(const SystemDef& sys);
    // El botón del RetroPad que manda cada lugar del rombo (abajo, derecha, izquierda, arriba) según
    // los botones del jugador; -1 si no hay. Lo usa el control en pantalla con estilo Xbox o PS5.
    std::array<int, 4> FaceIds(int player, const SystemDef& sys);

    // ---- Prueba del control (build 29)
    // Para mandos que la app no conoce: se aprieta abajo, derecha, izquierda, arriba y los hombros,
    // y la app aprende dónde está cada botón en ESE control (se guarda por su identidad).
    void StartPadTest(int slot);
    void SkipTestStep();
    void CancelPadTest();
    bool PadTesting() const { return test_.slot >= 0; }
    int TestSlot() const { return test_.slot; }
    int TestStep() const { return test_.step; }
    bool TestRepeated() const { return test_.repeated; }
    static const char* TestPrompt(int step);
    std::string TakeTestNote() { std::string c; c.swap(test_note_); return c; }
    // Mando nuevo que no se conoce: la app ofrece la prueba (-1 si no hay nada que ofrecer).
    int TestOffer() const { return test_offer_; }
    void DeclineTestOffer(); // «Ahora no»: no vuelve a preguntar por ese mando
    bool PadKnown(int slot) const;  // DualSense, Xbox… (se reconocen solos)
    bool PadTested(int slot) const; // ya hizo la prueba (o el arreglo rápido)
    // Arreglo rápido: «este control tiene A/B (o X/Y) cambiados».
    void SwapPadButtons(int slot, bool ab);
    bool PadSwapped(int slot, bool ab) const;
    void ForgetPadTest(int slot);
    void ResetProfile(int player, const SystemDef& sys);
    void ClearProfile(int player, const SystemDef& sys);

    PlayerConfig players[kPlayers];
    void SetPlayerPad(int player, int slot); // -1 = sin mando
    void ResolvePads();                      // reparte los mandos conectados entre los jugadores
    void ApplyRumble(const CoreHost& core, bool enabled);
    // Jugadores que tienen con qué jugar (mando conectado, o el teclado el 1): hasta el último que tiene.
    int ActivePlayers() const;
    // «Toma tu puesto»: el próximo botón que se apriete en cualquier mando le da ese mando al jugador.
    // Con varios en la cola, van en orden (Jugador 1, 2, 3…).
    void StartClaim(int player);
    void StartClaimAll();
    void CancelClaim() { claim_.clear(); }
    int Claiming() const { return claim_.empty() ? -1 : claim_.front(); }
    // Aviso pendiente para la pantalla («Jugador 3: Mando DualShock 4»).
    std::string TakeClaimNote() { std::string c; c.swap(claim_note_); return c; }
    // Saluda al mando: vibra un momento (para saber cuál es de quién).
    void Greet(int slot);

    // Vista en vivo: botones del RetroPad presionados ahora mismo por el jugador.
    uint16_t LiveButtons(int player, const SystemDef& sys);
    void LiveSticks(int player, float out[4]) const; // izq. x/y y der. x/y, de -1 a 1 (vista en vivo)
    std::string last_input;    // «Mando 1 · View» — el último botón que llegó, para la vista en vivo
    double last_input_time = 0;

    // Asignación interactiva.
    struct Capture {
        int player = -1;
        std::string sys;
        int button = -1;   // id del RetroPad, o el atajo si hotkey
        bool pad = false;
        bool hotkey = false;
        bool any = false;       // acepta tecla o botón de mando, lo que llegue primero
        std::vector<int> queue; // «Asignar uno por uno»: botones que faltan
    } capture;
    bool Capturing() const { return capture.button >= 0; }
    void StartCapture(int player, const SystemDef& sys, int button, bool pad, bool any = false);
    void StartWizard(int player, const SystemDef& sys, bool pad);
    void StartHotkeyCapture(Hotkey h, bool pad);
    void CancelCapture();

    // Atajos.
    std::array<SDL_Scancode, static_cast<int>(Hotkey::Count)> hk_keys{};
    std::array<int, static_cast<int>(Hotkey::Count)> hk_pad{};
    void ResetHotkeys();
    bool HotkeyHeld(Hotkey h) const;
    std::vector<Hotkey> TakeHotkeyPresses();
    bool menu_from_keyboard = false; // el último «Menú» vino del teclado (Esc) y no del mando
    bool MenuComboPressed(); // Select+Start en cualquier mando
    // Aviso pendiente de una asignación que choca con otra («Esa tecla también es el atajo…»).
    std::string TakeConflict() { std::string c; c.swap(conflict_); return c; }
    void ClearGameCodes() { game_codes_.clear(); }

    // Mandos conectados.
    struct PadInfo {
        SDL_JoystickID id;
        std::string name;
        PadFamily family;
        std::string family_name;
        int slot;
    };
    std::vector<PadInfo> Gamepads() const;
    PadFamily FamilyOfSlot(int slot) const;
    static std::string PadCodeLabel(int code, PadFamily family);
    static std::string KeyLabel(SDL_Scancode sc);

    // Inclinación (juegos con sensor en el cartucho, como Kirby Tilt 'n' Tumble).
    int tilt_source = 0; // 0 stick derecho, 1 sensor de movimiento del mando
    bool tilt_invert_x = false, tilt_invert_y = false;
    std::array<SDL_Scancode, 4> tilt_keys{SDL_SCANCODE_I, SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L};
    float Sensor(unsigned id);           // lo pide el núcleo (RETRO_SENSOR_*)
    void TiltNow(float* x, float* y, float* gyro); // -1..1, también para la vista en vivo
    bool PadHasMotion(int slot) const;

    float deadzone = 0.25f;
    bool stick_dpad = true;
    bool log_buttons = false;

    // Android, «puente» como Satronho NX: un mando que Android ve (Bluetooth o USB) pero SDL no toma
    // (p. ej. TERIOS T12) se lee directo de Android (Kotlin) y entra como un mando virtual de SDL. Así
    // sale en Controles y se juega igual que los demás. Si SDL lo toma después, el puente se quita.
    void BridgeOffer(int android_id, const std::string& name, int vendor = 0, int product = 0); // Kotlin lo ve como mando
    void BridgeRemove(int android_id);
    void BridgeButton(int android_id, int button, bool down);  // SDL_GamepadButton
    void BridgeAxis(int android_id, int axis, int value);      // SDL_GamepadAxis, -32768..32767
    void BridgeTick();                                         // cada cuadro: decide y conecta
    std::vector<int> BridgedIds() const;

private:
    struct Bridge {
        int android_id = -1;
        std::string name;
        int vendor = 0, product = 0;
        Uint64 since = 0;
        SDL_JoystickID jid = 0;
        SDL_Joystick* joy = nullptr;
        bool sdl_has_it = false; // SDL lo toma solo: no hace falta el puente
    };
    std::vector<Bridge> bridges_;
    bool RealGamepadFor(const Bridge& b) const;
    void BridgeDetach(Bridge& b);

    struct Open {
        SDL_Gamepad* pad;
        SDL_JoystickID id;
        bool trig[2];
        bool stick[8] = {}; // direcciones de las palancas pasadas del umbral (para asignar)
        PadFix fix;         // lo que aprendió la prueba del control (si no, el de siempre)
    };
    SDL_Gamepad* PadAt(int slot) const;
    bool PadCodeDown(int slot, int code) const;
    int RealCode(int slot, int code) const;    // lugar de siempre → lo que manda este control
    int LogicalCode(int slot, int real) const; // al revés
    void RefreshFixes();
    void OfferTestIfUnknown(int slot);

    struct GameCtl {
        std::string key, sys;
        bool active = false;
        int style = -1, by_position = -1;
        Mapping maps[kPlayers];
        bool has[kPlayers] = {};
    } game_;
    std::map<std::string, int> style_base_;  // estilo.<consola>
    std::map<std::string, bool> by_pos_;     // estilo.<consola>.posicion
    std::map<std::string, int> pad_style_;   // «<guid>.<consola>» → estilo elegido con ese mando
    std::map<std::string, PadFix> fixes_;    // <guid> → lo que aprendió la prueba
    std::map<std::string, int> tested_;      // <guid> → 1 probado, 2 «ahora no»
    struct PadTest {
        int slot = -1;
        SDL_JoystickID id = 0;
        std::string guid;
        int step = 0;
        bool repeated = false;
        std::array<int, kTestSteps> got{};
    } test_;
    std::string test_note_;
    int test_offer_ = -1;
    std::map<std::string, Mapping>& ProfilesOf(const std::string& sys);
    void AssignCaptured(SDL_Scancode key, int pad_code);
    void Note(const std::string& what);

    std::map<std::string, std::map<std::string, Mapping>> profiles_;
    std::map<std::string, std::string> player_profile_[kPlayers];
    std::vector<Open> pads_;
    std::vector<Hotkey> presses_;
    std::vector<int> game_codes_; // botones del mando que usa el juego actual (no disparan atajos)
    bool GameUses(int code) const;
    std::string GuidOfSlot(int slot) const;
    bool combo_latched_ = false;
    std::vector<int> claim_;
    std::string claim_note_;
    std::string conflict_;
    uint64_t turbo_tick_ = 0;   // cuenta propia del turbo (no depende de los cuadros que dibuja el núcleo)
    uint16_t rumble_sent_[kPlayers][2] = {};
    Uint64 rumble_time_[kPlayers] = {};
    uint16_t logged_[kPlayers] = {};
};

} // namespace Satronho
