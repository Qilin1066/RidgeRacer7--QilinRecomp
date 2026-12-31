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
bool update_ok = true, create_ok = true;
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
    if (!create_ok) return -1;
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
    std::puts("ok");
}
