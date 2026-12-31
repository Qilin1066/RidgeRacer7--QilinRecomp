// A game's forces on a wheel (wheel_force.hpp's WheelForcePlayer), with a driver stood in for: no wheel is moved.
#include "qilin/host/wheel_force.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>

struct SDL_Joystick {
    SDL_JoystickID id;
};
struct SDL_Haptic {};

namespace {
SDL_Haptic device;
int references = 0, opened = 0, runs = 0, updates = 0, next = 0;
Uint32 features = SDL_HAPTIC_CONSTANT | SDL_HAPTIC_SPRING | SDL_HAPTIC_DAMPER;
bool update_ok = true, create_ok = true, run_ok = true;
size_t room = 16;  // how many effects the wheel holds
struct Made {
    SDL_HapticEffect effect;
    bool playing;
};
std::map<SDL_HapticEffectID, Made> made;

void expect(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}
const Made* of(Uint16 type) {
    for (const auto& [id, m] : made)
        if (m.effect.type == type) return &m;
    return nullptr;
}
}  // namespace

bool SDLCALL SDL_ClearError() { return true; }
bool SDLCALL SDL_SetError(const char*, ...) { return false; }
Uint16 SDLCALL SDL_GetJoystickVendor(SDL_Joystick*) { return 0x0eb7; }
Uint64 SDLCALL SDL_GetTicks() { return 0; }
bool SDLCALL SDL_JoystickConnected(SDL_Joystick*) { return true; }
SDL_JoystickType SDLCALL SDL_GetJoystickType(SDL_Joystick*) { return SDL_JOYSTICK_TYPE_WHEEL; }
SDL_JoystickID SDLCALL SDL_GetJoystickID(SDL_Joystick* j) { return j->id; }
bool SDLCALL SDL_InitSubSystem(SDL_InitFlags) { ++references; return true; }
void SDLCALL SDL_QuitSubSystem(SDL_InitFlags) { --references; }
SDL_Haptic* SDLCALL SDL_OpenHapticFromJoystick(SDL_Joystick*) { ++opened; return &device; }
void SDLCALL SDL_CloseHaptic(SDL_Haptic*) { expect(made.empty(), "effects given back first"); --opened; }
Uint32 SDLCALL SDL_GetHapticFeatures(SDL_Haptic*) { return features; }
SDL_HapticEffectID SDLCALL SDL_CreateHapticEffect(SDL_Haptic*, const SDL_HapticEffect* e) {
    if ((!create_ok && e->type == SDL_HAPTIC_CONSTANT) || made.size() >= room) return -1;
    made[next] = {*e, false};
    return next++;
}
bool SDLCALL SDL_UpdateHapticEffect(SDL_Haptic*, SDL_HapticEffectID id, const SDL_HapticEffect* e) {
    if (!update_ok) return false;
    ++updates;
    made.at(id).effect = *e;
    return true;
}
bool SDLCALL SDL_RunHapticEffect(SDL_Haptic*, SDL_HapticEffectID id, Uint32 times) {
    expect(times == 1, "never for ever");
    if (!run_ok) return false;
    ++runs;
    return made.at(id).playing = true;
}
bool SDLCALL SDL_StopHapticEffect(SDL_Haptic*, SDL_HapticEffectID id) { made.at(id).playing = false; return true; }
void SDLCALL SDL_DestroyHapticEffect(SDL_Haptic*, SDL_HapticEffectID id) { expect(made.erase(id) == 1, "given back once"); }

int main() {
    using qilin::host::WheelForcePlayer;
    using qilin::host::WheelForces;
    SDL_Joystick wheel{7};
    WheelForcePlayer player;
    WheelForces f;
    f.push = 1;
    player.play(f, 1, false, 0);
    expect(made.empty(), "no wheel, no force");

    features = SDL_HAPTIC_LEFTRIGHT;
    expect(!player.open(&wheel) && !opened && !references, "a driver without constant force");
    features = SDL_HAPTIC_CONSTANT | SDL_HAPTIC_SPRING | SDL_HAPTIC_DAMPER;
    expect(player.open(&wheel) && player.has_spring(), "a wheel with forces");

    f.push = 0.5f;
    player.play(f, 0.5f, false, 0);
    const Made* push = of(SDL_HAPTIC_CONSTANT);
    expect(push && push->playing && push->effect.constant.level == -8192 && push->effect.constant.direction.type == SDL_HAPTIC_STEERING_AXIS,
           "to the right is against SDL's force from the right, at the strength asked for");
    expect(push->effect.constant.length <= 1000 && push->effect.constant.delay == 0 && push->effect.constant.attack_length == 0, "it ends by itself");
    f.push = 0.25f;
    player.play(f, 0.5f, false, 3);
    expect(!updates, "not more often than the wheel takes");
    player.play(f, 0.5f, true, 10);
    expect(updates == 1 && push->effect.constant.level == 4096 && runs == 1, "changed as it plays, and the other way round");
    player.play(f, 0.5f, true, 100);
    expect(updates == 1 && runs == 1, "nothing sent for nothing new");
    player.play(f, 0.5f, true, 260);
    expect(runs == 2, "played on before it ends");

    f.spring = {true, -0.1f, 0.1f, 1, 1, 0.5f, 0.5f};
    f.friction.on = true;
    player.play(f, 1, false, 300);
    const Made* spring = of(SDL_HAPTIC_SPRING);
    expect(spring && spring->playing && spring->effect.condition.right_coeff[0] == 32767 && spring->effect.condition.left_sat[0] == 32768 &&
           spring->effect.condition.center[0] == 0 && spring->effect.condition.deadband[0] > 6000, "a spring");
    expect(!of(SDL_HAPTIC_FRICTION), "nothing the driver hasn't got");
    player.play({}, 1, false, 320);
    expect(!of(SDL_HAPTIC_CONSTANT)->playing && !of(SDL_HAPTIC_SPRING)->playing, "no force: stopped at once");
    player.play(f, 1, false, 340);
    player.play(f, 0, false, 360);
    expect(!of(SDL_HAPTIC_CONSTANT)->playing && !of(SDL_HAPTIC_SPRING)->playing, "strength 0 is none");
    player.play(f, 1, false, 380);
    player.stop();
    expect(!of(SDL_HAPTIC_CONSTANT)->playing && !of(SDL_HAPTIC_SPRING)->playing, "stopped");

    update_ok = create_ok = false;
    f.push = -1;
    for (Uint64 now = 400; now < 1400; now += 10) player.play(f, 1, false, now);
    expect(player.refused() == 3 && !of(SDL_HAPTIC_CONSTANT) && of(SDL_HAPTIC_SPRING)->playing, "a driver that refuses one effect isn't asked for ever, and the others play on");
    player.unplug(8);
    expect(player.is_open(), "another device unplugged");
    player.unplug(7);
    expect(!player.is_open() && made.empty() && !opened && !references, "all given back");

    // A wheel that holds one effect, and has the spring already as the first push comes.
    update_ok = create_ok = true;
    room = 1;
    expect(player.open(&wheel), "opened again");
    f = {};
    f.spring = {true, 0, 0, 1, 1, 1, 1};
    player.play(f, 1, false, 2000);
    expect(of(SDL_HAPTIC_SPRING)->playing, "the spring in the one place");
    f.push = 0.5f;
    for (Uint64 now = 2010; now < 9000; now += 10) player.play(f, 1, false, now);
    expect(of(SDL_HAPTIC_CONSTANT) && of(SDL_HAPTIC_CONSTANT)->playing, "makes room for the push");
    room = 16;
    for (Uint64 now = 9000; now < 15000; now += 10) player.play(f, 1, false, now);
    expect(of(SDL_HAPTIC_SPRING) && of(SDL_HAPTIC_SPRING)->playing, "what was refused is asked for again, seconds later");
    // Another program had the wheel for a while: SDL takes it back at an update, not at a run.
    run_ok = false;
    const int before = updates;
    player.play(f, 1, false, 15600);
    player.play(f, 1, false, 15610);
    expect(updates > before, "sent whole after a run that failed");
    run_ok = true;
    for (Uint64 now = 15620; now < 22000; now += 10) player.play(f, 1, false, now);
    expect(of(SDL_HAPTIC_CONSTANT)->playing && of(SDL_HAPTIC_SPRING)->playing, "and it plays on");
    f.damper = {true, 0, 0, -1, 0.5f, 1, 1};
    player.play(f, 1, false, 22010);
    expect(of(SDL_HAPTIC_DAMPER)->effect.condition.left_coeff[0] == 0 && of(SDL_HAPTIC_DAMPER)->effect.condition.right_coeff[0] == 16384,
           "a damper never drives the wheel on");
    player.close();
    expect(made.empty() && !opened && !references, "all given back again");
    expect(WheelForcePlayer::ends_with_program(0x046d, false) && !WheelForcePlayer::ends_with_program(0x046d, true) &&
           WheelForcePlayer::ends_with_program(0x0eb7, true), "no force that would outlive the program");

    // When they are played, and how much of them.
    qilin::host::WheelForceGate gate;
    uint64_t pictures = 1, now = 100000;
    const auto look = [&](float wanted, bool held = false) {
        WheelForces asked;
        asked.push = wanted, asked.spring.on = true;
        const float part = gate.look(asked, held, pictures, now);
        return part * asked.push;
    };
    const auto drive = [&](int frames) {
        float last = 0;
        for (int i = 0; i < frames; ++i) ++pictures, now += 16, last = look(i & 1 ? 1.0f : 0.99f);
        return last;
    };
    expect(look(1) == 0 && drive(10) < 0.2f && drive(80) > 0.98f, "from nothing up to all of it in a second");
    now += 400;
    expect(look(1) > 0.98f, "a late picture");
    now += 200;
    expect(look(1) == 0, "no new picture: the game loads or hangs, and nothing pushes");
    expect(drive(5) < 0.2f && drive(80) > 0.98f, "gently again");
    expect(look(1, true) == 0 && drive(5) < 0.2f && drive(80) > 0.98f, "and after the menu, the pause and another window");
    for (int i = 0; i < 250; ++i) ++pictures, now += 16, look(0.7f);
    expect(look(0.7f) == 0 && look(0.6f) > 0.5f, "a push nobody takes back ends, the next one plays");
    std::puts("ok");
}
