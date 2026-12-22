//
// Frame bookkeeping for the data port, free of libcamera (principle 7).
//
// A fixed set of handles (in the server, one libcamera::Request per framebuffer) is created once
// and moves between two places:
//  - the free list: idle, owned by the server, ready for the next capture;
//  - the pending FIFO: a frame in progress, oldest at the front.
//
// A pending frame is Capturing (the camera owns its handle), then Ready (captured, waiting to be
// sent), then InFlight (being sent; only ever the front, and at most one). Every handle is in exactly
// one of the two places at all times, and all of it is guarded by one mutex.
//

#ifndef PENDING_FRAMES_H
#define PENDING_FRAMES_H

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>


template <class Handle>
class PendingFrames
{
public:

    enum class State { Capturing, Ready, InFlight };

    struct Frame
    {
        Handle handle;
        uint64_t image_id;    // the client's value, never checked
        uint64_t frame_seq;   // the server's own number for the frame
        State state;
    };

    struct Counts
    {
        size_t capturing = 0;
        size_t ready = 0;
        size_t inFlight = 0;
        size_t free = 0;
    };

    // All handles start free. frame_seq numbers start at firstSeq and go up by one per capture.
    PendingFrames(std::vector<Handle> handles, uint64_t firstSeq);

    PendingFrames(const PendingFrames&) = delete;
    PendingFrames& operator=(const PendingFrames&) = delete;

    // Take a free handle for a new capture and add it to the back as Capturing.
    // Returns nothing if every handle is in use.
    std::optional<Frame> acquire(uint64_t image_id);

    // The capture could not be started (e.g. the camera refused it): remove it and free its handle.
    // Only a Capturing frame can be abandoned. Returns whether it was found.
    bool abandon(Handle handle);

    // The camera has finished with a Capturing frame. Returns whether it was found.
    bool markReady(Handle handle);

    // The camera finished a Capturing frame without an image (cancelled or failed): remove it and
    // free its handle. Returns the frame, if it was found.
    std::optional<Frame> discard(Handle handle);

    // Discard every Capturing frame, e.g. after a camera was lost with frames still in it. Their handles
    // go back to the pool. Returns them, oldest first.
    std::vector<Frame> discardCapturing();

    // If nothing is in flight and the front is Ready, mark it InFlight and return it.
    std::optional<Frame> startSend();

    // The in-flight frame was delivered: remove it and free its handle. Returns it, if there was one.
    std::optional<Frame> release();

    // The connection ended: the in-flight frame, if any, goes back to Ready to be sent again.
    void resetInFlight();

    // Replace every handle, e.g. after the camera was reopened with new buffers. Only while nothing is
    // pending; returns whether it was done.
    bool reset(std::vector<Handle> handles);

    Counts counts() const;
    size_t capacity() const;
    bool empty() const;

    // Every pending frame, oldest first.
    std::vector<Frame> pending() const;

    // Wait until nothing is pending, or the timeout passes. Returns whether it is empty.
    bool waitUntilEmpty(std::chrono::milliseconds timeout) const;

private:

    // Lock held.
    typename std::deque<Frame>::iterator find(Handle handle, State state);

    mutable std::mutex mutex_;
    mutable std::condition_variable emptied_;

    std::deque<Frame> pending_;
    std::vector<Handle> free_;
    size_t capacity_;
    uint64_t nextSeq_;
};


template <class Handle>
PendingFrames<Handle>::PendingFrames(std::vector<Handle> handles, uint64_t firstSeq)
    : free_(std::move(handles)), nextSeq_(firstSeq)
{
    capacity_ = free_.size();
}


template <class Handle>
std::optional<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::acquire(uint64_t image_id)
{
    std::lock_guard lock(mutex_);

    if (free_.empty())
        return std::nullopt;

    const Frame frame{free_.back(), image_id, nextSeq_++, State::Capturing};
    free_.pop_back();

    pending_.push_back(frame);

    return frame;
}


template <class Handle>
bool PendingFrames<Handle>::abandon(Handle handle)
{
    return discard(handle).has_value();
}


template <class Handle>
bool PendingFrames<Handle>::markReady(Handle handle)
{
    std::lock_guard lock(mutex_);

    const auto it = find(handle, State::Capturing);

    if (it == pending_.end())
        return false;

    it->state = State::Ready;

    return true;
}


template <class Handle>
std::optional<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::discard(Handle handle)
{
    std::lock_guard lock(mutex_);

    const auto it = find(handle, State::Capturing);

    if (it == pending_.end())
        return std::nullopt;

    const Frame frame = *it;

    pending_.erase(it);
    free_.push_back(frame.handle);

    if (pending_.empty())
        emptied_.notify_all();

    return frame;
}


template <class Handle>
std::vector<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::discardCapturing()
{
    std::lock_guard lock(mutex_);

    std::vector<Frame> discarded;

    for (const Frame& frame : pending_)
    {
        if (frame.state == State::Capturing)
            discarded.push_back(frame);
    }

    std::erase_if(pending_, [](const Frame& frame) { return frame.state == State::Capturing; });

    for (const Frame& frame : discarded)
        free_.push_back(frame.handle);

    if (pending_.empty())
        emptied_.notify_all();

    return discarded;
}


template <class Handle>
std::optional<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::startSend()
{
    std::lock_guard lock(mutex_);

    if (pending_.empty() || pending_.front().state != State::Ready)
        return std::nullopt;

    pending_.front().state = State::InFlight;

    return pending_.front();
}


template <class Handle>
std::optional<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::release()
{
    std::lock_guard lock(mutex_);

    if (pending_.empty() || pending_.front().state != State::InFlight)
        return std::nullopt;

    const Frame frame = pending_.front();

    pending_.pop_front();
    free_.push_back(frame.handle);

    if (pending_.empty())
        emptied_.notify_all();

    return frame;
}


template <class Handle>
void PendingFrames<Handle>::resetInFlight()
{
    std::lock_guard lock(mutex_);

    if (!pending_.empty() && pending_.front().state == State::InFlight)
        pending_.front().state = State::Ready;
}


template <class Handle>
typename PendingFrames<Handle>::Counts PendingFrames<Handle>::counts() const
{
    std::lock_guard lock(mutex_);

    Counts counts;
    counts.free = free_.size();

    for (const Frame& frame : pending_)
    {
        switch (frame.state)
        {
        case State::Capturing: counts.capturing++; break;
        case State::Ready:     counts.ready++;     break;
        case State::InFlight:  counts.inFlight++;  break;
        }
    }

    return counts;
}


template <class Handle>
bool PendingFrames<Handle>::reset(std::vector<Handle> handles)
{
    std::lock_guard lock(mutex_);

    if (!pending_.empty())
        return false;

    free_ = std::move(handles);
    capacity_ = free_.size();

    return true;
}


template <class Handle>
size_t PendingFrames<Handle>::capacity() const
{
    std::lock_guard lock(mutex_);

    return capacity_;
}


template <class Handle>
bool PendingFrames<Handle>::empty() const
{
    std::lock_guard lock(mutex_);

    return pending_.empty();
}


template <class Handle>
std::vector<typename PendingFrames<Handle>::Frame> PendingFrames<Handle>::pending() const
{
    std::lock_guard lock(mutex_);

    return {pending_.begin(), pending_.end()};
}


template <class Handle>
bool PendingFrames<Handle>::waitUntilEmpty(std::chrono::milliseconds timeout) const
{
    std::unique_lock lock(mutex_);

    return emptied_.wait_for(lock, timeout, [this] { return pending_.empty(); });
}


template <class Handle>
typename std::deque<typename PendingFrames<Handle>::Frame>::iterator
PendingFrames<Handle>::find(Handle handle, State state)
{
    return std::find_if(pending_.begin(), pending_.end(), [&](const Frame& frame)
    {
        return frame.handle == handle && frame.state == state;
    });
}


#endif //PENDING_FRAMES_H
