//
// Whether the camera's frames have reached new settings, for settling (see Main::pump()).
//
// After an exposure or gain change, throwaway frames are taken with the new settings until one shows
// they have been applied. libcamera's Raspberry Pi pipeline says so directly: on each frame it reports
// which request's settings the frame was taken with (controls::rpi::ControlListSequence, here
// FrameInfo::settingsFrom). A frame taken with the settings of the first request that carried the new
// ones, or of a later one, is settled. The frame's exposure and gain values are not compared: the
// sensor rounds them, so a small change could look applied when it isn't.
//

#ifndef SETTLE_CHECK_H
#define SETTLE_CHECK_H

#include <algorithm>
#include <cstdint>
#include <optional>

#include "camera_backend.h"


class SettleCheck
{
public:

    enum class Result
    {
        Applied,     // taken with the new settings
        NotYet,      // taken with earlier ones
        Unknown,     // the camera didn't say which request's settings the frame was taken with
    };

    // Start checking for new settings. Every frame given to applied() from now on must have been
    // queued with them, and in the order they were queued.
    void start()
    {
        first_.reset();
    }

    // Whether this frame, queued with the new settings, was taken with them.
    Result applied(const Completion& completion)
    {
        if (!completion.info.settingsFrom)
            return Result::Unknown;

        // Frames come back in the order they were queued, so the first one seen is the first request
        // with these settings. Request 0 is never relied on: the camera reports 0 for its frames before
        // any request's settings have reached it.
        if (!first_)
            first_ = std::max<uint64_t>(completion.request, 1);

        return *completion.info.settingsFrom >= *first_ ? Result::Applied : Result::NotYet;
    }

private:

    std::optional<uint64_t> first_;
};


#endif //SETTLE_CHECK_H
