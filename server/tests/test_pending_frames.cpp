//
// PendingFrames, the data port's frame bookkeeping: FIFO order, refusal when every handle is in use,
// the in-flight frame going back to Ready, handles returning to the free list, and no handle ever
// lost or duplicated.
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

    CHECK_EQ(frames.startSend()->image_id, uint64_t{1});
    CHECK_EQ(frames.counts().inFlight, size_t{1});

    frames.resetInFlight();

    CHECK_EQ(frames.counts().inFlight, size_t{0});
    CHECK_EQ(frames.counts().ready, size_t{2});

    // The same frame is sent again, first.
    CHECK_EQ(frames.startSend()->image_id, uint64_t{1});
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


TEST(pending_frames_discard_capturing_keeps_captured_frames)
{
    Frames frames(int_handles(5), 1);

    // A camera lost with frames in it: 1 in flight, 1 Ready, and 2 still Capturing between them.
    capture_ready(frames, 10);
    frames.acquire(11);
    capture_ready(frames, 12);
    frames.acquire(13);

    CHECK(frames.startSend().has_value());

    const std::vector<Frames::Frame> lost = frames.discardCapturing();

    std::vector<uint64_t> lostIds;

    for (const Frames::Frame& frame : lost)
        lostIds.push_back(frame.image_id);

    CHECK(lostIds == (std::vector<uint64_t>{11, 13}));

    // The captured frames are untouched, still in order, and the lost ones' handles are free again.
    const Frames::Counts counts = frames.counts();
    CHECK_EQ(counts.capturing, size_t{0});
    CHECK_EQ(counts.ready, size_t{1});
    CHECK_EQ(counts.inFlight, size_t{1});
    CHECK_EQ(counts.free, size_t{3});

    CHECK_EQ(frames.release()->image_id, uint64_t{10});
    CHECK_EQ(frames.startSend()->image_id, uint64_t{12});
    CHECK(frames.release().has_value());

    CHECK(frames.empty());
    CHECK_EQ(frames.counts().free, size_t{5});

    // Nothing Capturing: nothing discarded.
    CHECK(frames.discardCapturing().empty());
}


TEST(pending_frames_never_lose_or_duplicate_a_handle)
{
    constexpr int HANDLES = 5;

    Frames frames(int_handles(HANDLES), 1);
    std::mt19937 random(12345);

    // What the camera holds, in the order it was given them.
    std::vector<int> capturing;
    uint64_t nextId = 0;

    for (int step = 0; step < 10000; step++)
    {

        switch (random() % 7)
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
        }

        // Every handle is in exactly one place: free, or one pending frame.
        const Frames::Counts counts = frames.counts();
        CHECK_EQ(counts.free + counts.capturing + counts.ready + counts.inFlight, size_t{HANDLES});
        CHECK(counts.inFlight <= 1);
        CHECK_EQ(counts.capturing, capturing.size());

        std::vector<int> seen;

        for (const Frames::Frame& frame : frames.pending())
            seen.push_back(frame.handle);

        std::sort(seen.begin(), seen.end());
        CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());

        // The in-flight frame, if any, is the front.
        const std::vector<Frames::Frame> pending = frames.pending();

        for (size_t i = 1; i < pending.size(); i++)
            CHECK(pending[i].state != State::InFlight);
    }
}
