// The lock on the free voices of the game's sound library (sound_voices.hpp).
#include "sound_voices.hpp"

#include <mutex>

namespace rr7 {
namespace {

constinit std::mutex g_mutex;

}  // namespace

void sound_voices_enter() { g_mutex.lock(); }
void sound_voices_leave() { g_mutex.unlock(); }

}  // namespace rr7
