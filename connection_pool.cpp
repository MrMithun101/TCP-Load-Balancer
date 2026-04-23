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

//Initialize Constructor
ConnectionPool::ConnectionPool(std::string host, int port, int max_size) : host_(host), port_(port), max_size_(max_size){
    // Connections are created lazily in acquire()
}

int ConnectionPool::acquire()
{
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!idle_connections_.empty()) {
            int fd = idle_connections_.front();
            idle_connections_.pop_front();
            return fd;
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

void ConnectionPool::release(int fd)
{
    {
       std::unique_lock<std::mutex> lock(mutex_); // Lock the mutex to access the task deque
       idle_connections_.push_back(fd); // Add the new task to the task deque
   }
   cv_.notify_one(); // Notify one worker thread that there is a new task to execute
}

// Destructor

ConnectionPool:: ~ConnectionPool()
{
    for (int fd : idle_connections_){
        close(fd);
    }
}

