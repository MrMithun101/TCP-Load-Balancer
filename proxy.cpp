#include <iostream>
#include <cerrno>
#include <cstring>
#include <algorithm>
#include <unistd.h>
#include <sys/socket.h>
#include "proxy.h"

#ifdef __linux__

// ── Linux: epoll ──────────────────────────────────────────────────────────────
#include <sys/epoll.h>

bool Proxy::forward(int client_fd, int backend_fd)
{
    int epoll_fd = epoll_create1(0);
    if (epoll_fd == -1) {
        std::cerr << "epoll_create1 failed: " << strerror(errno) << std::endl;
        return false;
    }

    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLRDHUP; // EPOLLRDHUP detects half-close (peer shut down its write side)

    ev.data.fd = client_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &ev);

    ev.data.fd = backend_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, backend_fd, &ev);

    struct epoll_event events[2];
    char buffer[4096];

    // Track which sides have finished sending (half-close state)
    bool client_done  = false; // client has stopped sending (its write side is closed)
    bool backend_done = false; // backend has stopped sending (its write side is closed)

    while (!client_done || !backend_done) {
        int n = epoll_wait(epoll_fd, events, 2, -1);
        if (n == -1) {
            std::cerr << "epoll_wait failed: " << strerror(errno) << std::endl;
            break;
        }

        for (int i = 0; i < n; i++) {
            int src_fd  = events[i].data.fd;
            int dst_fd  = (src_fd == client_fd) ? backend_fd : client_fd;
            bool& src_done = (src_fd == client_fd) ? client_done : backend_done;

            // Data available to read — forward it
            if (events[i].events & EPOLLIN) {
                ssize_t bytes_read = read(src_fd, buffer, sizeof(buffer));
                if (bytes_read > 0) {
                    ssize_t written = 0;
                    while (written < bytes_read) {
                        ssize_t r = write(dst_fd, buffer + written, bytes_read - written);
                        if (r == -1) {
                            std::cerr << "Write error: " << strerror(errno) << std::endl;
                            close(epoll_fd);
                            // Return false: backend may be in a bad state
                            return (dst_fd == client_fd);
                        }
                        written += r;
                    }
                }
            }

            // Half-close: peer shut down its write side (or fully closed)
            // Tell the other side we are done sending, but keep reading any remaining data
            if (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                if (!src_done) {
                    shutdown(dst_fd, SHUT_WR); // Signal to other side: no more data coming
                    src_done = true;
                }
            }
        }
    }

    close(epoll_fd);
    // backend_done == true means nginx closed its side, so the backend fd is no longer usable
    return !backend_done;
}

#else

// ── macOS / other: select ─────────────────────────────────────────────────────
#include <sys/select.h>

bool Proxy::forward(int client_fd, int backend_fd)
{
    char buffer[4096];
    bool client_done  = false;
    bool backend_done = false;

    while (!client_done || !backend_done) {
        fd_set read_fds;
        FD_ZERO(&read_fds);

        if (!client_done)  FD_SET(client_fd,  &read_fds);
        if (!backend_done) FD_SET(backend_fd, &read_fds);

        int nfds = std::max(client_fd, backend_fd) + 1;
        int ready = select(nfds, &read_fds, NULL, NULL, NULL);
        if (ready == -1) {
            std::cerr << "Error in select: " << strerror(errno) << std::endl;
            break;
        }

        // Forward data from client to backend
        if (!client_done && FD_ISSET(client_fd, &read_fds)) {
            ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer));
            if (bytes_read > 0) {
                ssize_t written = 0;
                while (written < bytes_read) {
                    ssize_t r = write(backend_fd, buffer + written, bytes_read - written);
                    if (r == -1) {
                        std::cerr << "Error writing to backend: " << strerror(errno) << std::endl;
                        return false;
                    }
                    written += r;
                }
            } else {
                // Client shut down its write side — tell backend no more data is coming
                shutdown(backend_fd, SHUT_WR);
                client_done = true;
            }
        }

        // Forward data from backend to client
        if (!backend_done && FD_ISSET(backend_fd, &read_fds)) {
            ssize_t bytes_read = read(backend_fd, buffer, sizeof(buffer));
            if (bytes_read > 0) {
                ssize_t written = 0;
                while (written < bytes_read) {
                    ssize_t r = write(client_fd, buffer + written, bytes_read - written);
                    if (r == -1) {
                        std::cerr << "Error writing to client: " << strerror(errno) << std::endl;
                        return true; // client side failed, backend may still be ok
                    }
                    written += r;
                }
            } else {
                // Backend shut down its write side — tell client no more data is coming
                shutdown(client_fd, SHUT_WR);
                backend_done = true;
            }
        }
    }

    // Return true only if backend connection is still healthy (can be reused)
    return !backend_done;
}

#endif
