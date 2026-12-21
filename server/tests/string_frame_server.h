//
// The data port's connection handling without the camera: a FrameSendServer whose frames are strings.
// push() plays the camera: it takes a handle, stores the frame's bytes and marks it Ready.
//

#ifndef SERVER_TESTS_STRING_FRAME_SERVER_H
#define SERVER_TESTS_STRING_FRAME_SERVER_H

#include <exception>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <string>
#include <vector>

#include "pending_frames.h"
#include "servers.h"


// Handles 0 .. count-1, all free.
inline std::vector<int> int_handles(int count)
{
    std::vector<int> handles(count);
    std::iota(handles.begin(), handles.end(), 0);

    return handles;
}


class StringFrameServer : public FrameSendServer<int>
{
public:

    explicit StringFrameServer(int port, int handles = 4)
        : FrameSendServer(port, frames), frames(int_handles(handles), 1) {}

    ~StringFrameServer() override
    {
        stop();
    }

    // Capture a frame holding text. Returns false if every handle is in use.
    bool push(const std::string& text)
    {
        const std::optional<Frames::Frame> frame = frames.acquire(0);

        if (!frame)
            return false;

        {
            std::lock_guard lock(payloadMutex_);
            payloads_[frame->handle] = text;
        }

        frames.markReady(frame->handle);
        frameReady();

        return true;
    }

    // Built after the base class, which only keeps a reference to it until start() runs the worker.
    PendingFrames<int> frames;

protected:

    bool sendFrame(const Frame& frame) override
    {
        std::string text;

        {
            std::lock_guard lock(payloadMutex_);
            text = payloads_.at(frame.handle);
        }

        try
        {
            write_all(getClientFd(), text);
            return true;
        }
        catch (const std::exception& e)
        {
            std::cerr << "Test send failed: " << e.what() << '\n';
            return false;
        }
    }

private:

    std::mutex payloadMutex_;
    std::map<int, std::string> payloads_;
};


#endif //SERVER_TESTS_STRING_FRAME_SERVER_H
