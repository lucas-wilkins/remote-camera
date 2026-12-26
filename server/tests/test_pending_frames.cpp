//
// PendingFrames, the data port's frame bookkeeping: FIFO order, refusal when every handle is in use,
// the in-flight frame going back to Ready, handles returning to the free list, lending handles for
// throwaway frames, captures waiting for a handle, and no handle ever lost or duplicated.
//

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <vector>

#include "check.h"
#include "pending_frames.h"
#include "string_frame_server.h"


using Frames = PendingFrames<int>;
using State = Frames::State;


// Capture a frame and mark it Ready, as the camera would. Returns its handle.
static int capture_ready(Frames& frames, uint64_t image_id)
{
    const std::optional<Frames::Frame> frame = frames.acquire(image_id);
    CHECK(frame.has_value());

    CHECK(frames.markReady(frame->handle));

    return frame->handle;
}


TEST(pending_frames_come_out_in_fifo_order)
{
    Frames frames(int_handles(4), 100);

    capture_ready(frames, 7);
    capture_ready(frames, 7);
    capture_ready(frames, 3);

    std::vector<uint64_t> ids;
    std::vector<uint64_t> seqs;

    while (std::optional<Frames::Frame> frame = frames.startSend())
    {
        ids.push_back(frame->image_id);
        seqs.push_back(frame->frame_seq);

        CHECK(frames.release().has_value());
    }

    CHECK(ids == (std::vector<uint64_t>{7, 7, 3}));
    CHECK(seqs == (std::vector<uint64_t>{100, 101, 102}));
}


TEST(pending_frames_front_must_be_ready_before_sending)
{
    Frames frames(int_handles(4), 1);

    const int first = frames.acquire(1)->handle;
    const int second = frames.acquire(2)->handle;

    // The second frame is ready, but the first is still capturing, so nothing is sent yet.
    CHECK(frames.markReady(second));
    CHECK(!frames.startSend().has_value());

    CHECK(frames.markReady(first));
    CHECK_EQ(frames.startSend()->image_id, uint64_t{1});

    // Only one frame is ever in flight.
    CHECK(!frames.startSend().has_value());
}


TEST(pending_frames_refused_when_full)
{
    Frames frames(int_handles(3), 1);

    CHECK(frames.acquire(1).has_value());
    CHECK(frames.acquire(2).has_value());
    CHECK(frames.acquire(3).has_value());

    CHECK(!frames.acquire(4).has_value());
    CHECK_EQ(frames.counts().free, size_t{0});
}


TEST(pending_frames_in_flight_goes_back_to_ready_on_disconnect)
{
    Frames frames(int_handles(4), 1);

    capture_ready(frames, 1);
    capture_ready(frames, 2);

    const std::optional<Frames::Frame> first = frames.startSend();
    CHECK_EQ(first->image_id, uint64_t{1});
    CHECK_EQ(first->attempt, uint16_t{0});
    CHECK_EQ(frames.counts().inFlight, size_t{1});

    frames.resetInFlight();

    CHECK_EQ(frames.counts().inFlight, size_t{0});
    CHECK_EQ(frames.counts().ready, size_t{2});

    // The same frame is sent again, first, as its next attempt.
    const std::optional<Frames::Frame> again = frames.startSend();
    CHECK_EQ(again->image_id, uint64_t{1});
    CHECK_EQ(again->frame_seq, first->frame_seq);
    CHECK_EQ(again->attempt, uint16_t{1});
}


TEST(pending_frames_release_returns_handle_to_free_list)
{
    Frames frames(int_handles(1), 1);

    const int handle = capture_ready(frames, 1);
    CHECK(!frames.acquire(2).has_value());

    CHECK(frames.startSend().has_value());
    CHECK_EQ(frames.release()->handle, handle);

    CHECK(frames.empty());
    CHECK_EQ(frames.acquire(2)->handle, handle);
}


TEST(pending_frames_abandon_and_discard_free_only_capturing_frames)
{
    Frames frames(int_handles(4), 1);

    // A capture the camera refused.
    const int refused = frames.acquire(1)->handle;
    CHECK(frames.abandon(refused));
    CHECK_EQ(frames.counts().free, size_t{4});

    // A capture the camera cancelled.
    const int cancelled = frames.acquire(2)->handle;
    CHECK_EQ(frames.discard(cancelled)->image_id, uint64_t{2});
    CHECK_EQ(frames.counts().free, size_t{4});

    // A Ready or in-flight frame is not the camera's, so neither applies to it.
    const int ready = capture_ready(frames, 3);
    CHECK(!frames.abandon(ready));
    CHECK(!frames.discard(ready).has_value());

    CHECK(frames.startSend().has_value());
    CHECK(!frames.discard(ready).has_value());
    CHECK_EQ(frames.counts().inFlight, size_t{1});
}


TEST(pending_frames_lent_handle_is_neither_free_nor_pending)
{
    Frames frames(int_handles(2), 1);

    const std::optional<int> lent = frames.lend();
    CHECK(lent.has_value());

    CHECK_EQ(frames.counts().lent, size_t{1});
    CHECK_EQ(frames.counts().free, size_t{1});
    CHECK(frames.empty());

    // Only a lent handle can be given back, and only once.
    CHECK(frames.giveBack(*lent));
    CHECK(!frames.giveBack(*lent));

    CHECK_EQ(frames.counts().lent, size_t{0});
    CHECK_EQ(frames.counts().free, size_t{2});
}


TEST(pending_frames_capture_can_wait_for_a_lent_handle)
{
    Frames frames(int_handles(2), 1);

    // One buffer holds a frame for the client, the other is lent for a throwaway frame.
    capture_ready(frames, 1);
    const int lent = *frames.lend();

    // Nothing is free, but the lent handle is coming back, so one capture is accepted, and one only.
    CHECK(!frames.acquire(2).has_value());

    const std::optional<Frames::Frame> waiting = frames.reserve(2);
    CHECK(waiting.has_value());
    CHECK(waiting->state == State::Waiting);
    CHECK_EQ(waiting->frame_seq, uint64_t{2});

    CHECK(!frames.reserve(3).has_value());
    CHECK_EQ(frames.counts().waiting, size_t{1});

    // No handle until the lent one comes back.
    CHECK(!frames.bindNext().has_value());

    CHECK(frames.giveBack(lent));

    const std::optional<Frames::Frame> bound = frames.bindNext();
    CHECK(bound.has_value());
    CHECK_EQ(bound->handle, lent);
    CHECK(bound->state == State::Capturing);
    CHECK_EQ(bound->frame_seq, uint64_t{2});

    CHECK_EQ(frames.counts().waiting, size_t{0});
    CHECK_EQ(frames.counts().capturing, size_t{1});
}


TEST(pending_frames_refused_when_every_handle_holds_a_frame)
{
    Frames frames(int_handles(2), 1);

    capture_ready(frames, 1);
    capture_ready(frames, 2);

    // Nothing free or lent: the network hasn't freed a buffer, so a capture is refused either way.
    CHECK(!frames.reserve(3).has_value());
    CHECK(!frames.acquire(3).has_value());
    CHECK(!frames.lend().has_value());
}


TEST(pending_frames_waiting_captures_go_first_and_in_order)
{
    Frames frames(int_handles(3), 1);

    const int lent = *frames.lend();

    CHECK(frames.reserve(10).has_value());
    CHECK(frames.reserve(11).has_value());

    // A free handle exists, but captures already waiting must go first.
    CHECK(!frames.acquire(12).has_value());

    // Waiting frames don't block sending what is ahead of them, but nothing is sent while they wait.
    CHECK(!frames.startSend().has_value());

    CHECK_EQ(frames.nextWaiting()->image_id, uint64_t{10});
    CHECK_EQ(frames.bindNext()->image_id, uint64_t{10});
    CHECK_EQ(frames.nextWaiting()->image_id, uint64_t{11});
    CHECK_EQ(frames.bindNext()->image_id, uint64_t{11});
    CHECK(!frames.nextWaiting().has_value());

    // Each frame comes out in the order its capture was accepted.
    CHECK(frames.giveBack(lent));

    for (const Frames::Frame& frame : frames.pending())
        CHECK(frames.markReady(frame.handle).has_value());

    CHECK_EQ(frames.startSend()->image_id, uint64_t{10});
    CHECK(frames.release().has_value());
    CHECK_EQ(frames.startSend()->image_id, uint64_t{11});
}


TEST(pending_frames_reclaim_and_reset_free_lent_handles)
{
    Frames frames(int_handles(2), 1);

    CHECK(frames.lend().has_value());
    CHECK(frames.lend().has_value());

    // The camera stopped: the lent handles will never come back.
    frames.reclaimLent();

    CHECK_EQ(frames.counts().free, size_t{2});
    CHECK_EQ(frames.counts().lent, size_t{0});

    // A reset after reopening forgets anything still lent.
    CHECK(frames.lend().has_value());
    CHECK(frames.reset(int_handles(3)));

    CHECK_EQ(frames.counts().free, size_t{3});
    CHECK_EQ(frames.counts().lent, size_t{0});
    CHECK_EQ(frames.capacity(), size_t{3});
}


TEST(pending_frames_never_lose_or_duplicate_a_handle)
{
    constexpr int HANDLES = 5;

    Frames frames(int_handles(HANDLES), 1);
    std::mt19937 random(12345);

    // What the camera holds, in the order it was given them, and the handles lent for throwaway frames.
    std::vector<int> capturing;
    std::vector<int> lent;
    uint64_t nextId = 0;

    for (int step = 0; step < 20000; step++)
    {

        switch (random() % 11)
        {
        case 0:
        case 1:
            if (const std::optional<Frames::Frame> frame = frames.acquire(nextId++))
                capturing.push_back(frame->handle);
            break;

        case 2:
            // The camera completes requests in the order they were queued.
            if (!capturing.empty())
            {
                CHECK(frames.markReady(capturing.front()));
                capturing.erase(capturing.begin());
            }
            break;

        case 3:
            // A capture refused or cancelled, anywhere in what the camera holds.
            if (!capturing.empty())
            {
                const size_t index = random() % capturing.size();

                CHECK(frames.discard(capturing[index]).has_value());
                capturing.erase(capturing.begin() + index);
            }
            break;

        case 4:
            frames.startSend();
            break;

        case 5:
            frames.release();
            break;

        case 6:
            frames.resetInFlight();
            break;

        case 7:
            if (const std::optional<int> handle = frames.lend())
                lent.push_back(*handle);
            break;

        case 8:
            if (!lent.empty())
            {
                CHECK(frames.giveBack(lent.front()));
                lent.erase(lent.begin());
            }
            break;

        case 9:
            frames.reserve(nextId++);
            break;

        case 10:
            if (const std::optional<Frames::Frame> frame = frames.bindNext())
                capturing.push_back(frame->handle);
            break;
        }

        // Every handle is in exactly one place: free, lent, or one pending frame.
        const Frames::Counts counts = frames.counts();
        CHECK_EQ(counts.free + counts.lent + counts.capturing + counts.ready + counts.inFlight, size_t{HANDLES});
        CHECK(counts.inFlight <= 1);
        CHECK_EQ(counts.capturing, capturing.size());
        CHECK_EQ(counts.lent, lent.size());

        // Every waiting capture has a handle to come.
        CHECK(counts.waiting <= counts.free + counts.lent);

        std::vector<int> seen;

        for (const Frames::Frame& frame : frames.pending())
        {
            if (frame.state != State::Waiting)
                seen.push_back(frame.handle);
        }

        seen.insert(seen.end(), lent.begin(), lent.end());

        std::sort(seen.begin(), seen.end());
        CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());

        // The in-flight frame, if any, is the front.
        const std::vector<Frames::Frame> pending = frames.pending();

        for (size_t i = 1; i < pending.size(); i++)
            CHECK(pending[i].state != State::InFlight);

        // Waiting frames are all at the back.
        bool waitingSeen = false;

        for (const Frames::Frame& frame : pending)
        {
            if (frame.state == State::Waiting)
                waitingSeen = true;
            else
                CHECK(!waitingSeen);
        }
    }
}
