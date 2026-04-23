#include <iostream>
#include <cerrno>
#include <cstring>
#include <unistd.h>
#include "proxy.h"

#ifdef __linux__

// ── Linux: epoll ──────────────────────────────────────────────────────────────
#include <sys/epoll.h>

void Proxy::forward(int client_fd, int backend_fd)
{
    int epoll_fd = epoll_create1(0);
    if (epoll_fd == -1) {
        std::cerr << "epoll_create1 failed: " << strerror(errno) << std::endl;
        return;
    }

    // Register client and backend fds with epoll
    struct epoll_event ev;
    ev.events = EPOLLIN;

    ev.data.fd = client_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &ev);

    ev.data.fd = backend_fd;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, backend_fd, &ev);

    struct epoll_event events[2];
    char buffer[4096];

    while (true) {
        int n = epoll_wait(epoll_fd, events, 2, -1); // Wait indefinitely for events
        if (n == -1) {
            std::cerr << "epoll_wait failed: " << strerror(errno) << std::endl;
            break;
        }

        for (int i = 0; i < n; i++) {
            int src_fd = events[i].data.fd;
            int dst_fd = (src_fd == client_fd) ? backend_fd : client_fd;

            ssize_t bytes_read = read(src_fd, buffer, sizeof(buffer));
            if (bytes_read <= 0) {
                std::cerr << (src_fd == client_fd ? "Client" : "Backend")
                          << " Disconnected" << std::endl;
                close(epoll_fd);
                return;
            }

            // Write all bytes to destination
            ssize_t bytes_written = 0;
            while (bytes_written < bytes_read) {
                ssize_t result = write(dst_fd, buffer + bytes_written, bytes_read - bytes_written);
                if (result == -1) {
                    std::cerr << "Error writing to "
                              << (dst_fd == backend_fd ? "backend" : "client")
                              << ": " << strerror(errno) << std::endl;
                    close(epoll_fd);
                    return;
                }
                bytes_written += result;
            }
        }
    }

    close(epoll_fd);
}

#else

// ── macOS / other: select ─────────────────────────────────────────────────────
#include <sys/select.h>

void Proxy::forward(int client_fd, int backend_fd)
{
    while (true){
        // Set up the file descriptor set for select
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(client_fd, &read_fds);
        FD_SET(backend_fd, &read_fds);

        int select_fd = select(std::max(client_fd, backend_fd) + 1, &read_fds, NULL, NULL, NULL);
        if (select_fd == -1){
            std::cerr << "Error in select: " << strerror(errno) << std::endl;
            break;
        }

        char buffer[4096];
        ssize_t bytes_read;

        // Forward data from client to backend
        if (FD_ISSET(client_fd, &read_fds)){
            bytes_read = read(client_fd, buffer, sizeof(buffer));
            if (bytes_read <= 0){
                std::cerr << "Client Disconnected" << std::endl;
                break;
            }
            ssize_t bytes_written = 0;
            while (bytes_written < bytes_read){
                ssize_t result = write(backend_fd, buffer + bytes_written, bytes_read - bytes_written);
                if (result == -1){
                    std::cerr << "Error writing to backend: " << strerror(errno) << std::endl;
                    goto done;
                }
                bytes_written += result;
            }
        }

        // Forward data from backend to client
        if (FD_ISSET(backend_fd, &read_fds)){
            bytes_read = read(backend_fd, buffer, sizeof(buffer));
            if (bytes_read <= 0){
                std::cerr << "Backend Disconnected" << std::endl;
                break;
            }
            ssize_t bytes_written = 0;
            while (bytes_written < bytes_read){
                ssize_t result = write(client_fd, buffer + bytes_written, bytes_read - bytes_written);
                if (result == -1){
                    std::cerr << "Error writing to client: " << strerror(errno) << std::endl;
                    goto done;
                }
                bytes_written += result;
            }
        }
    }
done:;
}

#endif
