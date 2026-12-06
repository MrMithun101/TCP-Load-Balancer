#pragma once
#include "network.h"
#include <cstdint>
#include <poll.h>
#include <stdexcept>
#ifdef __linux__
#include <sys/epoll.h>
#endif
// One readiness set per worker session; this is not a shared reactor.
class SessionReadiness {
public:
    SessionReadiness(int client, int backend) : fds_{client, backend} {
#ifdef __linux__
        epoll_ = Socket(epoll_create1(EPOLL_CLOEXEC));
        if (!epoll_) throw std::runtime_error("epoll_create1 failed");
#endif
    }
    int wait(const short wanted[2], short ready[2], int timeout) {
        ready[0] = ready[1] = 0;
#ifdef __linux__
        for (int i = 0; i < 2; ++i) {
            if (wanted[i] == previous_[i]) continue;
            epoll_event event{}; event.data.u32 = static_cast<uint32_t>(i);
            if (wanted[i] & POLLIN) event.events |= EPOLLIN;
            if (wanted[i] & POLLOUT) event.events |= EPOLLOUT;
            int operation = !wanted[i] ? EPOLL_CTL_DEL : (!previous_[i] ? EPOLL_CTL_ADD : EPOLL_CTL_MOD);
            if (epoll_ctl(epoll_.get(), operation, fds_[i], &event) < 0) return -1;
            previous_[i] = wanted[i];
        }
        epoll_event events[2]{};
        int count = epoll_wait(epoll_.get(), events, 2, timeout);
        for (int i = 0; i < count; ++i) {
            short flags = 0;
            if (events[i].events & EPOLLIN) flags |= POLLIN;
            if (events[i].events & EPOLLOUT) flags |= POLLOUT;
            if (events[i].events & EPOLLHUP) flags |= POLLHUP;
            if (events[i].events & EPOLLERR) flags |= POLLERR;
            ready[events[i].data.u32] = flags;
        }
        return count;
#else
        pollfd events[2]{{wanted[0] ? fds_[0] : -1, wanted[0], 0}, {wanted[1] ? fds_[1] : -1, wanted[1], 0}};
        int count = poll(events, 2, timeout);
        ready[0] = events[0].revents; ready[1] = events[1].revents;
        return count;
#endif
    }
private:
    int fds_[2];
#ifdef __linux__
    Socket epoll_;
    short previous_[2]{0, 0};
#endif
};
