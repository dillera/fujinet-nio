#include "doctest.h"

#include "fujinet/config/fuji_config.h"
#include "fujinet/io/core/channel.h"
#include "fujinet/platform/posix/pty_channel.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

// A reply bigger than the slave's input queue (about 1 KB on macOS) must reach
// a peer that reads it more slowly than the channel writes it. The master is
// non-blocking, so before the fix write() gave up at the first EAGAIN and the
// rest of the frame was lost.
TEST_CASE("PtyChannel write delivers a frame larger than the PTY queue to a slow reader")
{
    char dir[] = "/tmp/fn-pty-test-XXXXXX";
    REQUIRE(::mkdtemp(dir) != nullptr);
    const std::string link = std::string(dir) + "/pty";

    fujinet::config::FujiConfig config;
    config.channel.ptyPath = link;
    auto channel = fujinet::platform::posix::create_pty_channel(config);
    REQUIRE(channel != nullptr);

    const int slave = ::open(link.c_str(), O_RDWR | O_NOCTTY);
    REQUIRE(slave >= 0);
    termios tio{};
    REQUIRE(::tcgetattr(slave, &tio) == 0);
    ::cfmakeraw(&tio);
    REQUIRE(::tcsetattr(slave, TCSANOW, &tio) == 0);

    std::vector<std::uint8_t> frame(16 * 1024);
    for (std::size_t i = 0; i < frame.size(); ++i) {
        frame[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }

    std::thread writer([&] { channel->write(frame.data(), frame.size()); });

    // Let the writer fill the queue, then drain it in small, slow reads.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::vector<std::uint8_t> got;
    std::uint8_t buf[64];
    while (got.size() < frame.size()) {
        pollfd pfd{slave, POLLIN, 0};
        if (::poll(&pfd, 1, 3000) <= 0) {
            break;
        }
        const ssize_t n = ::read(slave, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        got.insert(got.end(), buf, buf + n);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    writer.join();

    CHECK(got.size() == frame.size());
    CHECK(got == frame);

    ::close(slave);
    channel.reset();
    ::rmdir(dir);
}

// A client that exits leaves the master reporting POLLHUP while write() still
// says EAGAIN once the queue is full. write() must drop the frame and return.
TEST_CASE("PtyChannel write returns when the peer has closed the PTY")
{
    char dir[] = "/tmp/fn-pty-test-XXXXXX";
    REQUIRE(::mkdtemp(dir) != nullptr);
    const std::string link = std::string(dir) + "/pty";

    fujinet::config::FujiConfig config;
    config.channel.ptyPath = link;
    std::shared_ptr<fujinet::io::Channel> channel =
        fujinet::platform::posix::create_pty_channel(config);
    REQUIRE(channel != nullptr);

    const int slave = ::open(link.c_str(), O_RDWR | O_NOCTTY);
    REQUIRE(slave >= 0);
    termios tio{};
    REQUIRE(::tcgetattr(slave, &tio) == 0);
    ::cfmakeraw(&tio);
    REQUIRE(::tcsetattr(slave, TCSANOW, &tio) == 0);
    ::close(slave);

    // Detached, and sharing the channel: a write that never returns fails the
    // test instead of hanging the run.
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([channel, done] {
        const std::vector<std::uint8_t> frame(256 * 1024, 0x55);
        channel->write(frame.data(), frame.size());
        done->store(true);
    }).detach();

    for (int i = 0; i < 500 && !done->load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(done->load());

    channel.reset();
    ::rmdir(dir);
}
