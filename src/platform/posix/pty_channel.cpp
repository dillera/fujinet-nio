#include "fujinet/platform/posix/pty_channel.h"

#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <string>
#include <unistd.h>

#if defined(__linux__)
    #include <pty.h>
#elif defined(__APPLE__)
    #include <util.h>
#else
    #include <pty.h>
#endif

namespace fujinet::platform::posix {

class PtyChannel : public fujinet::io::Channel {
public:
    explicit PtyChannel(int masterFd, std::string symlinkPath = "")
        : _masterFd(masterFd)
        , _symlinkPath(std::move(symlinkPath))
    {}

    ~PtyChannel() override
    {
        if (_masterFd >= 0) {
            ::close(_masterFd);
        }
        if (!_symlinkPath.empty()) {
            ::unlink(_symlinkPath.c_str());
        }
    }

    bool available() override
    {
        if (_masterFd < 0) {
            return false;
        }

        pollfd pfd{};
        pfd.fd = _masterFd;
        pfd.events = POLLIN;

        const int ret = ::poll(&pfd, 1, 0);
        if (ret <= 0) {
            return false;
        }
        return (pfd.revents & POLLIN) != 0;
    }

    std::size_t read(std::uint8_t* buffer, std::size_t maxLen) override
    {
        if (_masterFd < 0) {
            return 0;
        }

        const ssize_t n = ::read(_masterFd, buffer, maxLen);
        if (n <= 0) {
            return 0;
        }
        return static_cast<std::size_t>(n);
    }

    void write(const std::uint8_t* buffer, std::size_t len) override
    {
        if (_masterFd < 0) {
            return;
        }

        const std::uint8_t* ptr = buffer;
        std::size_t remaining = len;

        // The master is non-blocking, and the slave's input queue is small
        // (about 1 KB on macOS): a large frame fills it before the peer has
        // read anything. Wait for room instead of dropping the rest, and give
        // up on the frame once nothing has been accepted for kStallLimit.
        constexpr std::chrono::milliseconds kStallLimit{2000};
        auto deadline = std::chrono::steady_clock::now() + kStallLimit;

        while (remaining > 0) {
            const ssize_t n = ::write(_masterFd, ptr, remaining);
            if (n > 0) {
                remaining -= static_cast<std::size_t>(n);
                ptr += n;
                deadline = std::chrono::steady_clock::now() + kStallLimit;
                continue;
            }
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                break;
            }

            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                break;
            }
            pollfd pfd{};
            pfd.fd = _masterFd;
            pfd.events = POLLOUT;
            const int ret = ::poll(&pfd, 1, static_cast<int>(left.count()));
            if (ret < 0 && errno == EINTR) {
                continue;
            }
            // POLLHUP: the peer closed the slave, so no room will ever appear.
            if (ret <= 0 || (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                break;
            }
        }
    }

    bool supports_readable_wait() const override
    {
        return _masterFd >= 0;
    }

    bool wait_for_readable(std::chrono::milliseconds timeout) override
    {
        if (_masterFd < 0) {
            return false;
        }

        pollfd pfd{};
        pfd.fd = _masterFd;
        pfd.events = POLLIN;

        int ret;
        do {
            ret = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
        } while (ret < 0 && errno == EINTR);

        return ret > 0 && (pfd.revents & POLLIN) != 0;
    }

private:
    int _masterFd;
    std::string _symlinkPath;
};

std::unique_ptr<fujinet::io::Channel> create_pty_channel(const config::FujiConfig& config)
{
    int masterFd = -1;
    int slaveFd = -1;
    char slaveName[256] = {0};

    if (::openpty(&masterFd, &slaveFd, slaveName, nullptr, nullptr) != 0) {
        std::perror("openpty");
        return nullptr;
    }

    ::close(slaveFd);

    const int flags = ::fcntl(masterFd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(masterFd, F_SETFL, flags | O_NONBLOCK);
    }

    std::string symlinkPath;
    if (!config.channel.ptyPath.empty()) {
        ::unlink(config.channel.ptyPath.c_str());
        if (::symlink(slaveName, config.channel.ptyPath.c_str()) == 0) {
            symlinkPath = config.channel.ptyPath;
            std::cout << "[PtyChannel] Created symlink: " << symlinkPath << " -> " << slaveName << std::endl;
        } else {
            std::perror("symlink");
        }
    }

    std::cout << "[PtyChannel] Created PTY. Connect to slave: "
              << slaveName << std::endl;

    return std::make_unique<PtyChannel>(masterFd, std::move(symlinkPath));
}

} // namespace fujinet::platform::posix
