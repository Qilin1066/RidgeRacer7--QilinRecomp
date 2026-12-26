// The locks on the game's lists of textures, and each thread's own mark for their ids (texture_lists.hpp).
#include "texture_lists.hpp"

#include <mutex>

namespace rr7 {
namespace {

constinit std::mutex g_cells;
constinit std::mutex g_groups;
constinit thread_local bool t_in_cells = false;
constinit thread_local uint32_t t_mark = 0;  // (the global's own first value)

}  // namespace

void texture_cells_enter() {
    g_cells.lock();
    t_in_cells = true;
}
void texture_cells_leave() {
    if (!t_in_cells) return;
    t_in_cells = false;
    g_cells.unlock();
}
void texture_groups_enter() { g_groups.lock(); }
void texture_groups_leave() { g_groups.unlock(); }
void texture_id_mark_set(uint64_t mark) { t_mark = static_cast<uint32_t>(mark); }
uint64_t texture_id_mark() { return t_mark; }

}  // namespace rr7
