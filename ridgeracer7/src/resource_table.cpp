// The lock on the game's table of textures by id (resource_table.hpp).
#include "resource_table.hpp"

#include <mutex>

namespace rr7 {
namespace {

constinit std::mutex g_mutex;

}  // namespace

void resource_table_enter() { g_mutex.lock(); }
void resource_table_leave() { g_mutex.unlock(); }

}  // namespace rr7
