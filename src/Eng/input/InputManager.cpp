#include "InputManager.h"

#include <atomic>
#include <vector>

namespace Eng {
// Named (not anonymous) namespace: InputManagerImp has external linkage and
// holds these as members - internal-linkage member types trip -Wsubobject-linkage
namespace imp {
// Lock-free single-producer / single-consumer ring; capacity is a power of two.
// The producer writes slot tail, the consumer reads slots [head, tail); neither
// ever touches a slot owned by the other side.
struct SpscRing {
    std::vector<input_event_t> buffer;
    std::atomic<size_t> head{0};
    std::atomic<size_t> tail{0};

    void Init(const size_t capacity) { buffer.resize(capacity); }

    bool Push(const input_event_t &evt) {
        const size_t t = tail.load(std::memory_order_relaxed);
        if (t - head.load(std::memory_order_acquire) >= buffer.size()) {
            return false; // full: drop the new event
        }
        buffer[t & (buffer.size() - 1)] = evt;
        tail.store(t + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread: pops the front slot when its hw_time_us is due.
    bool PopEligible(const uint64_t time_us, input_event_t &evt) {
        const size_t h = head.load(std::memory_order_relaxed);
        if (h == tail.load(std::memory_order_acquire)) {
            return false;
        }
        const input_event_t &front = buffer[h & (buffer.size() - 1)];
        if (front.hw_time_us > time_us) {
            return false; // single producer: the front is the oldest, none are due
        }
        evt = front;
        head.store(h + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread: snapshot of [head, tail) without popping.
    size_t Count() const { return tail.load(std::memory_order_acquire) - head.load(std::memory_order_relaxed); }

    const input_event_t &Front(const size_t i) const {
        const size_t h = head.load(std::memory_order_relaxed);
        return buffer[(h + i) & (buffer.size() - 1)];
    }
};
} // namespace imp

namespace {
constexpr size_t DISCRETE_CAPACITY = 2048;
constexpr size_t MOVE_CAPACITY = 8192;

bool IsMoveEvent(const eInputEvent type) {
    return type == eInputEvent::MouseMove || type == eInputEvent::TouchMove;
}
} // namespace

struct InputManagerImp {
    imp::SpscRing discrete;
    imp::SpscRing moves;
    KeyState keys;
};

Eng::InputManager::InputManager() {
    imp_ = std::make_unique<InputManagerImp>();
    imp_->discrete.Init(DISCRETE_CAPACITY);
    imp_->moves.Init(MOVE_CAPACITY);
}

Eng::InputManager::~InputManager() = default;

void Eng::InputManager::Push(input_event_t evt) {
    if (IsMoveEvent(evt.type)) {
        imp_->moves.Push(evt);
    } else {
        imp_->discrete.Push(evt);
    }
}

bool Eng::InputManager::PollEvent(const uint64_t time_us, input_event_t &evt) {
    if (!imp_->discrete.PopEligible(time_us, evt) && !imp_->moves.PopEligible(time_us, evt)) {
        return false;
    }

    if (evt.type == eInputEvent::KeyDown) {
        imp_->keys.Set(evt.code, true);
    } else if (evt.type == eInputEvent::KeyUp) {
        imp_->keys.Set(evt.code, false);
    }

    return true;
}

size_t Eng::InputManager::PeekPending(input_event_t *out, const size_t max_count) const {
    // Merge the two rings by capture time so the consumer sees push order
    size_t d = 0, m = 0, n = 0;
    const size_t dcount = imp_->discrete.Count();
    const size_t mcount = imp_->moves.Count();

    while (n < max_count && (d < dcount || m < mcount)) {
        bool take_move;
        if (d >= dcount) {
            take_move = true;
        } else if (m >= mcount) {
            take_move = false;
        } else {
            take_move = imp_->moves.Front(m).hw_time_us < imp_->discrete.Front(d).hw_time_us;
        }
        out[n++] = take_move ? imp_->moves.Front(m++) : imp_->discrete.Front(d++);
    }

    return n;
}

const KeyState &Eng::InputManager::keys() const { return imp_->keys; }
} // namespace Eng
