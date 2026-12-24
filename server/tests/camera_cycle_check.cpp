//
// Pi check for the real camera code (the camera group in server/tests/pi_checks.py). Run on the Raspberry Pi, with the camera
// attached and nothing else using it:
//
//     server/build/camera_cycle_check [cycles]
//
// Opens and closes the camera through LibcameraBackend, as the server does when it reopens a lost camera,
// several times in one process. Each cycle checks that:
//  - the camera opens, and every buffer's mapped memory can be read;
//  - every queued buffer comes back exactly once;
//  - when stop() is called with every buffer queued, each one comes back exactly once, inside stop();
//  - nothing comes back after stop() has returned;
//  - closing frees everything: the number of open files and memory mappings is the same after every cycle.
//
// Prints PASS or FAIL for each cycle, and exits non-zero if any fails.
//

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "libcamera_backend.h"


namespace
{

constexpr std::chrono::seconds COMPLETION_TIMEOUT{10};
constexpr std::chrono::milliseconds LATE_WAIT{500};
constexpr int64_t EXPOSURE_US = 10000;


// Counts what the camera returns for each buffer. Completions arrive on libcamera's thread.
class Returns
{
public:

    void reset(size_t buffers)
    {
        std::lock_guard lock(mutex_);

        counts_.assign(buffers, 0);
        unknown_ = 0;
    }

    void add(const Completion& completion)
    {
        {
            std::lock_guard lock(mutex_);

            if (completion.buffer >= 0 && static_cast<size_t>(completion.buffer) < counts_.size())
                counts_[completion.buffer]++;
            else
                unknown_++;
        }

        changed_.notify_all();
    }

    // Wait until every buffer has come back at least once.
    bool waitAll(std::chrono::seconds timeout)
    {
        std::unique_lock lock(mutex_);

        return changed_.wait_for(lock, timeout, [this]
        {
            for (const int count : counts_)
            {
                if (count == 0)
                    return false;
            }

            return true;
        });
    }

    // An empty string if every buffer came back exactly once; otherwise what went wrong.
    std::string problems() const
    {
        std::lock_guard lock(mutex_);

        std::string text;

        for (size_t buffer = 0; buffer < counts_.size(); buffer++)
        {
            if (counts_[buffer] != 1)
                text += std::format(" buffer {} came back {} times;", buffer, counts_[buffer]);
        }

        if (unknown_ > 0)
            text += std::format(" {} completion(s) for unknown buffers;", unknown_);

        return text;
    }

    int total() const
    {
        std::lock_guard lock(mutex_);

        int sum = unknown_;

        for (const int count : counts_)
            sum += count;

        return sum;
    }

private:

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<int> counts_;
    int unknown_ = 0;
};


size_t openFiles()
{
    size_t count = 0;

    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator("/proc/self/fd"))
        count++;

    return count;
}


size_t mappings()
{
    std::ifstream maps("/proc/self/maps");

    size_t count = 0;
    std::string line;

    while (std::getline(maps, line))
        count++;

    return count;
}


// Queue every buffer. Returns an empty string, or the first error.
std::string queueAll(CameraBackend& camera)
{
    for (size_t buffer = 0; buffer < camera.bufferCount(); buffer++)
    {
        const std::string error = camera.queue(static_cast<int>(buffer), FrameSettings{EXPOSURE_US, 1.0f, 0});

        if (!error.empty())
            return std::format("queue({}) failed: {}", buffer, error);
    }

    return "";
}


// Read the first and last byte of every plane, so a bad mapping fails here rather than in the server.
size_t touchPlanes(const CameraBackend& camera)
{
    size_t total = 0;
    unsigned sum = 0;

    for (size_t buffer = 0; buffer < camera.bufferCount(); buffer++)
    {
        for (const std::span<const std::byte>& plane : camera.planes(static_cast<int>(buffer)))
        {
            if (plane.empty())
                continue;

            sum += static_cast<unsigned>(plane.front()) + static_cast<unsigned>(plane.back());
            total += plane.size();
        }
    }

    // Keep the reads from being optimised away.
    volatile unsigned sink = sum;
    (void)sink;

    return total;
}


// One open-use-close cycle. Returns an empty string if it passed; otherwise what went wrong.
std::string cycle(CameraBackend& camera, Returns& returns, std::string& detail)
{
    if (std::string error = camera.open(); !error.empty())
        return std::format("open failed: {}", error);

    // Any failure from here on must still close the camera.
    auto fail = [&camera](std::string reason)
    {
        camera.stop();
        camera.close();

        return reason;
    };

    const size_t buffers = camera.bufferCount();

    if (buffers == 0)
        return fail("no buffers");

    const size_t bytes = touchPlanes(camera);

    if (bytes == 0)
        return fail("the buffers have no mapped memory");

    // Every queued buffer comes back exactly once.
    returns.reset(buffers);

    if (std::string error = queueAll(camera); !error.empty())
        return fail(error);

    if (!returns.waitAll(COMPLETION_TIMEOUT))
        return fail(std::format("not every buffer came back within {} s:{}", COMPLETION_TIMEOUT.count(), returns.problems()));

    std::this_thread::sleep_for(LATE_WAIT);

    if (std::string problems = returns.problems(); !problems.empty())
        return fail(std::format("running:{}", problems));

    // Stopped with every buffer queued: each comes back exactly once, inside stop().
    returns.reset(buffers);

    if (std::string error = queueAll(camera); !error.empty())
        return fail(error);

    camera.stop();

    if (std::string problems = returns.problems(); !problems.empty())
    {
        camera.close();
        return std::format("stop() with every buffer queued:{}", problems);
    }

    // Nothing after stop() has returned.
    const int atStop = returns.total();

    std::this_thread::sleep_for(LATE_WAIT);

    if (returns.total() != atStop)
    {
        camera.close();
        return std::format("{} completion(s) arrived after stop() returned", returns.total() - atStop);
    }

    camera.close();

    detail = std::format("{} buffers, {} bytes mapped", buffers, bytes);

    return "";
}

}


int main(int argc, char** argv)
{
    const int cycles = argc > 1 ? std::max(2, std::atoi(argv[1])) : 5;

    Returns returns;

    LibcameraBackend camera;
    camera.onComplete = [&returns](const Completion& completion) { returns.add(completion); };

    int failed = 0;
    size_t firstFiles = 0;
    size_t firstMappings = 0;

    for (int i = 1; i <= cycles; i++)
    {
        std::string detail;
        std::string error = cycle(camera, returns, detail);

        const size_t files = openFiles();
        const size_t maps = mappings();

        // The first cycle starts libcamera's own threads and files, which stay; later cycles must match it.
        if (i == 1)
        {
            firstFiles = files;
            firstMappings = maps;
        }
        else if (error.empty() && (files != firstFiles || maps != firstMappings))
        {
            error = std::format("something wasn't freed: {} open files and {} mappings, after cycle 1 {} and {}",
                files, maps, firstFiles, firstMappings);
        }

        if (error.empty())
        {
            std::cout << std::format("PASS  cycle {}: {}; {} open files, {} mappings\n", i, detail, files, maps);
        }
        else
        {
            std::cout << std::format("FAIL  cycle {}: {}\n", i, error);
            failed++;
        }
    }

    std::cout << std::format("\n{} of {} cycles passed\n", cycles - failed, cycles);

    return failed == 0 ? 0 : 1;
}
