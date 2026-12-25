// Event queues and ports (system calls 128-130 and 134-138): how threads,
// timers, the sound system and the SPUs tell a thread that something
// happened.
//
// An event is four 64-bit numbers: where it came from, and three of data.
// A queue holds up to as many as it was made for (127 at most); a thread
// receives from it, waiting if it is empty. A port, once connected to a
// queue, is something to send from. The receive call returns the event in
// registers r4 to r7, not through its pointer: the game's own code stores
// them (read off the code after each `sc`).
//
// Threads waiting to receive are woken in the queue's order (first come, or
// by priority: kernel_sched.hpp), and an event sent while one waits goes
// straight to the one woken.
#include "events.hpp"

#include <new>
#include <vector>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// An event queue has a fixed capacity. Allocate its storage at creation so posting and
// receiving never need a container allocation while holding the queue lock.
struct EventFifo {
    explicit EventFifo(size_t capacity) : slots(capacity) {}

    bool empty() const { return used == 0; }
    bool push(const Event& event) {
        if (used == slots.size()) return false;
        size_t tail = head + used;
        if (tail >= slots.size()) tail -= slots.size();
        slots[tail] = event;
        ++used;
        return true;
    }
    Event pop() {
        const auto event = slots[head];
        if (++head == slots.size()) head = 0;
        --used;
        return event;
    }
    void clear() { head = used = 0; }

private:
    std::vector<Event> slots;
    size_t head = 0, used = 0;
};

struct Queue {
    explicit Queue(size_t capacity) : events(capacity) {}
    std::mutex mutex;
    WaitQueue receivers;      // (while any waits, no event is queued: each goes to one of them)
    EventFifo events;
    uint64_t key = 0;
    uint32_t type = kEventQueuePpu;
    bool destroyed = false;
};
ObjectTable<Queue> g_queues(0x8D000001u);
std::mutex g_keys_mutex;
std::map<uint64_t, uint32_t> g_keys;  // a queue's key (if it has one) -> its id

// Called with the key mutex held for named queues.
uint32_t add_queue(size_t capacity, WakeOrder order, uint32_t type, uint64_t key) {
    uint32_t id = 0;
    try {
        auto queue = std::make_shared<Queue>(capacity);
        queue->receivers.set_order(order);
        queue->key = key;
        queue->type = type;
        id = g_queues.add(std::move(queue));
        if (id && key) g_keys.emplace(key, id);
        return id;
    } catch (const std::bad_alloc&) {
        if (id) g_queues.remove(id);
        return 0;
    }
}

struct Port {
    std::mutex mutex;
    uint64_t name = 0;
    uint32_t queue = 0;  // the queue it is connected to, or 0
    bool destroyed = false;
};
ObjectTable<Port> g_ports(0x0E000001u);

bool guest_span(uint32_t address, uint32_t size) {
    return address && uint64_t{address} + size <= (uint64_t{1} << 32);
}

// Called with the port locked, before acquiring the mutex of a new queue.
bool port_connected(Port& port) {
    if (port.queue && !event_queue_exists(port.queue)) port.queue = 0;
    return port.queue != 0;
}

// Takes the next event from a queue, waiting for one (for `timeout` microseconds if that isn't 0).
uint64_t receive(Queue& queue, Event& event, uint64_t timeout) {
    Blocking blocking;  // (before the lock: the token is taken back once the lock is let go)
    std::unique_lock lock(queue.mutex);
    if (queue.destroyed) return kEsrch;
    if (!queue.events.empty()) {
        event = queue.events.pop();
        return kOk;
    }
    Waiter self;
    self.thread = current_thread();
    queue.receivers.push(self);
    blocking.release();
    if (!self.wait(lock, timeout)) {
        queue.receivers.remove(self);
        return kEtimedout;
    }
    if (self.status != kOk) return self.status;
    event = {self.data[0], self.data[1], self.data[2], self.data[3]};
    return kOk;
}

uint64_t remove_queue(uint32_t id, bool force) {
    const auto queue = g_queues.find(id);
    if (!queue) return kEsrch;
    {
        const std::lock_guard lock(queue->mutex);
        if (queue->destroyed) return kEsrch;
        if (!force && !queue->receivers.empty()) return kEbusy;
        queue->destroyed = true;
        queue->events.clear();
        while (Waiter* const w = queue->receivers.pop()) {
            w->status = kEcanceled;
            w->wake();
        }
    }
    if (queue->key) {
        const std::lock_guard lock(g_keys_mutex);
        g_keys.erase(queue->key);
    }
    g_queues.remove(id);
    return kOk;
}

// sys_event_queue_create(sys_event_queue_t* id, attribute*, key, size)
void sys_event_queue_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), attr = static_cast<uint32_t>(c.r[4]);
    const uint64_t key = c.r[5];
    const int32_t size = static_cast<int32_t>(c.r[6]);
    if (!guest_span(out, 4) || !guest_span(attr, 8)) {
        c.r[3] = kEfault;
        return;
    }
    // The console's own answers: a size of 1 to 127, a protocol of FIFO or priority, a type of 1 (a queue for PPU
    // threads) or 2 (for SPU threads). Anything else is EINVAL there, and so here; but a shipped game never asks for it,
    // so each is logged by name too (it is the runtime that has misread the call, more likely than the game).
    const uint32_t protocol = load32(attr), type = load32(attr + 4);
    if (size <= 0 || size > 127 || (protocol != kSyncFifo && protocol != kSyncPriority) || (type != kEventQueuePpu && type != kEventQueueSpu)) {
        qilin::rt::log("sys_event_queue_create: size %d, protocol %u, type %u, which the console refuses (EINVAL)", size, protocol, type);
        c.r[3] = kEinval;
        return;
    }
    std::unique_lock keys(g_keys_mutex, std::defer_lock);
    if (key) {
        keys.lock();
        if (g_keys.contains(key)) { c.r[3] = kEexist; return; }
    }
    const auto order = protocol == kSyncFifo ? WakeOrder::Fifo : WakeOrder::Priority;
    const uint32_t id = add_queue(static_cast<size_t>(size), order, type, key);
    if (!id) { c.r[3] = kEagain; return; }
    store32(out, id);
    c.r[3] = kOk;
}

// Forced destruction cancels waiters. Normal destruction leaves a busy queue alone.
void sys_event_queue_destroy(Cpu& c) {
    const auto id = static_cast<uint32_t>(c.r[3]), mode = static_cast<uint32_t>(c.r[4]);
    c.r[3] = mode > 1 ? kEinval : remove_queue(id, mode == 1);
}

// sys_event_queue_receive(id, sys_event_t* unused, timeout in microseconds; 0 waits for ever): the event, in r4 to r7.
void sys_event_queue_receive(Cpu& c) {
    Queue* const queue = g_queues.look(static_cast<uint32_t>(c.r[3]));
    const uint64_t timeout = c.r[5];
    if (!queue) {
        c.r[3] = kEsrch;
        return;
    }
    if (queue->type != kEventQueuePpu) {
        c.r[3] = kEinval;
        return;
    }
    Event event;
    const uint64_t result = receive(*queue, event, timeout);
    if (result != kOk) {
        c.r[3] = result;
        return;
    }
    c.r[4] = event.source;
    c.r[5] = event.data1;
    c.r[6] = event.data2;
    c.r[7] = event.data3;
    c.r[3] = kOk;
}

// sys_event_port_create(sys_event_port_t* id, type, name): `name` is what its events say they came from.
void sys_event_port_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    if (!guest_span(out, 4)) {
        c.r[3] = kEfault;
        return;
    }
    // Type 1, a local port, is the one this runtime models. Type 3 (an IPC port, sending to another process's queue by
    // its key) is valid on the console but not modelled: it stops the game, naming it. Anything else the console
    // refuses (EINVAL), as here, logged.
    const auto type = static_cast<uint32_t>(c.r[4]);
    if (type == 3) qilin::rt::fatal("sys_event_port_create with type 3 (an IPC port), which this runtime doesn't model");
    if (type != 1) {
        qilin::rt::log("sys_event_port_create: type %u, which the console refuses (EINVAL)", type);
        c.r[3] = kEinval;
        return;
    }
    try {
        auto port = std::make_shared<Port>();
        port->name = c.r[5];
        const auto id = g_ports.add(std::move(port));
        if (id) store32(out, id);
        c.r[3] = id ? kOk : kEagain;
    } catch (const std::bad_alloc&) {
        c.r[3] = kEagain;
    }
}

// sys_event_port_destroy(id): not while it is connected.
void sys_event_port_destroy(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]);
    const auto port = g_ports.find(id);
    if (!port) {
        c.r[3] = kEsrch;
        return;
    }
    {
        const std::lock_guard lock(port->mutex);
        if (port->destroyed) { c.r[3] = kEsrch; return; }
        if (port_connected(*port)) {
            c.r[3] = kEisconn;
            return;
        }
        port->destroyed = true;
    }
    g_ports.remove(id);
    c.r[3] = kOk;
}

// sys_event_port_connect_local(port, queue)
void sys_event_port_connect_local(Cpu& c) {
    const auto port = g_ports.find(static_cast<uint32_t>(c.r[3]));
    const uint32_t id = static_cast<uint32_t>(c.r[4]);
    const auto queue = g_queues.find(id);
    if (!port || !queue) {
        c.r[3] = kEsrch;
        return;
    }
    const std::lock_guard port_lock(port->mutex);
    if (port->destroyed) { c.r[3] = kEsrch; return; }
    const bool connected = port_connected(*port);
    const std::lock_guard queue_lock(queue->mutex);
    if (queue->destroyed) { c.r[3] = kEsrch; return; }
    if (connected) {
        c.r[3] = kEisconn;
        return;
    }
    port->queue = id;
    c.r[3] = kOk;
}

// sys_event_port_disconnect(port)
void sys_event_port_disconnect(Cpu& c) {
    const auto port = g_ports.find(static_cast<uint32_t>(c.r[3]));
    if (!port) {
        c.r[3] = kEsrch;
        return;
    }
    const std::lock_guard lock(port->mutex);
    if (port->destroyed) { c.r[3] = kEsrch; return; }
    if (!port_connected(*port)) {
        c.r[3] = kEnotconn;
        return;
    }
    port->queue = 0;
    c.r[3] = kOk;
}

// sys_event_port_send(port, data1, data2, data3): busy if the queue is full.
void sys_event_port_send(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]);
    Port* const port = g_ports.look(id);
    if (!port) {
        c.r[3] = kEsrch;
        return;
    }
    uint32_t queue;
    uint64_t source;
    {
        const std::lock_guard lock(port->mutex);
        if (port->destroyed) { c.r[3] = kEsrch; return; }
        queue = port->queue;
        // A port made with no name says its events come from the process and the port itself.
        source = port->name ? port->name : (uint64_t{1} << 32) | id;
    }
    if (!queue) {
        c.r[3] = kEnotconn;
        return;
    }
    const uint64_t result = send_event(queue, {source, c.r[4], c.r[5], c.r[6]});
    c.r[3] = result == kEsrch ? kEnotconn : result;
}

constexpr NativeSystemCall kCalls[] = {
    {128, sys_event_queue_create},  {129, sys_event_queue_destroy},      {130, sys_event_queue_receive},   {134, sys_event_port_create},
    {135, sys_event_port_destroy},  {136, sys_event_port_connect_local}, {137, sys_event_port_disconnect}, {138, sys_event_port_send},
};

}  // namespace

bool event_queue_exists(uint32_t queue_id) {
    return event_queue_type(queue_id) != 0;
}

uint32_t event_queue_type(uint32_t queue_id) {
    const auto queue = g_queues.find(queue_id);
    if (!queue) return 0;
    const std::lock_guard lock(queue->mutex);
    return queue->destroyed ? 0 : queue->type;
}

uint64_t send_event(uint32_t queue_id, const Event& event) {
    Queue* const queue = g_queues.look(queue_id);
    if (!queue) return kEsrch;
    Wakes wakes;  // (before the lock: the one woken is told once the lock is let go)
    const std::lock_guard lock(queue->mutex);
    if (queue->destroyed) return kEsrch;
    if (Waiter* const w = queue->receivers.pop()) {
        w->data[0] = event.source, w->data[1] = event.data1, w->data[2] = event.data2, w->data[3] = event.data3;
        w->wake(&wakes);
        return kOk;
    }
    return queue->events.push(event) ? kOk : kEbusy;
}

uint64_t receive_event(uint32_t queue_id, Event& event) {
    Queue* const queue = g_queues.look(queue_id);
    if (!queue) return kEsrch;
    return receive(*queue, event, 0);
}

uint32_t make_event_queue(size_t capacity) {
    return add_queue(capacity, WakeOrder::Fifo, kEventQueuePpu, 0);
}

void destroy_event_queue(uint32_t id) {
    (void)remove_queue(id, true);
}

uint32_t event_queue_by_key(uint64_t key) {
    const std::lock_guard lock(g_keys_mutex);
    const auto it = g_keys.find(key);
    return it == g_keys.end() ? 0 : it->second;
}

std::span<const NativeSystemCall> event_system_calls() { return kCalls; }

}  // namespace rr7
