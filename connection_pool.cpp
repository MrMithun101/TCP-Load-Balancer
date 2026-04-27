#include <iostream>
#include "connection_pool.h"
#include <deque>
#include <string>
#include <mutex>
#include <condition_variable>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <vector>
#include <cstring>
#include <cerrno>

// Constructor — connections are created lazily in acquire()
ConnectionPool::ConnectionPool(std::string host, int port, int max_size)
    : host_(host), port_(port), max_size_(max_size) {}

// Destructor — close any idle connections still in the pool
ConnectionPool::~ConnectionPool()
{
    for (int fd : idle_connections_) {
        close(fd);
    }
}

// Return a healthy fd to the pool for reuse
void ConnectionPool::release(int fd)
{
    {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_connections_.push_back(fd);
    }
    cv_.notify_one();
}

int ConnectionPool::acquire()
{
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!idle_connections_.empty()) {
            int fd = idle_connections_.front();
            idle_connections_.pop_front();

            // Health check — verify connection is still alive
            char buf;
            int result = recv(fd, &buf, 1, MSG_PEEK | MSG_DONTWAIT);
            if (result == 0 || (result == -1 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                // Connection is dead — close and try next one
                close(fd);
                continue;
            }
            return fd; // Connection is alive
        }
    }

    // No idle connections available — create a new one on demand
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) {
        std::cerr << "Could not create socket in acquire()" << std::endl;
        return -1;
    }

    struct sockaddr_in address;
    address.sin_family = AF_INET;
    inet_pton(AF_INET, host_.c_str(), &address.sin_addr);
    address.sin_port = htons(port_);

    if (connect(fd, (struct sockaddr*)&address, sizeof(address)) == -1) {
        std::cerr << "Couldn't connect to backend " << host_ << ":" << port_
                  << " - " << strerror(errno) << std::endl;
        close(fd);
        return -1;
    }

    return fd;
}
