//
// SettleCheck, which decides when a throwaway frame shows new settings applied, from the camera's
// report of which request a frame's settings came from.
//

#include <cstdint>
#include <optional>

#include "camera_backend.h"
#include "check.h"
#include "settle_check.h"


static Completion frame(uint64_t request, std::optional<uint64_t> settingsFrom, int64_t exposure = 0, float gain = 0.0f)
{
    Completion completion;
    completion.result = FrameResult::Ok;
    completion.request = request;
    completion.info.settingsFrom = settingsFrom;
    completion.info.exposure = exposure;
    completion.info.gain = gain;

    return completion;
}


TEST(settle_check_waits_for_the_first_request_with_the_settings)
{
    SettleCheck check;
    check.start();

    // Requests 10, 11, 12... carry the new settings; frames report older requests until it reaches them.
    CHECK(check.applied(frame(10, 7)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(11, 9)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(12, 10)) == SettleCheck::Result::Applied);
    CHECK(check.applied(frame(13, 12)) == SettleCheck::Result::Applied);
}


TEST(settle_check_restarts_with_new_settings)
{
    SettleCheck check;

    check.start();
    CHECK(check.applied(frame(4, 2)) == SettleCheck::Result::NotYet);

    // A new change: only requests from 20 on carry it.
    check.start();
    CHECK(check.applied(frame(20, 5)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(21, 19)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(22, 20)) == SettleCheck::Result::Applied);
}


TEST(settle_check_never_relies_on_request_zero)
{
    SettleCheck check;
    check.start();

    // Straight after the camera opens, frames report 0 before any request's settings reached it.
    CHECK(check.applied(frame(0, 0)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(1, 0)) == SettleCheck::Result::NotYet);
    CHECK(check.applied(frame(2, 1)) == SettleCheck::Result::Applied);
}


TEST(settle_check_does_not_guess_from_values)
{
    SettleCheck check;
    check.start();

    // No report of which request's settings the frame was taken with: the values alone don't decide.
    CHECK(check.applied(frame(5, std::nullopt, 10000, 2.0f)) == SettleCheck::Result::Unknown);
}
