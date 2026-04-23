#pragma once

#include <mutex>
#include <deque>
#include <condition_variable>
#include <string>

class ConnectionPool
{
    private:
        std::deque<int> idle_connections_;
        std::string host_;
        int port_;
        std::mutex mutex_;
        std::condition_variable cv_;
        int max_size_;

    //public
    public:

        //Constructor
        ConnectionPool(std::string host, int port, int max_size);
        ~ConnectionPool();

        int acquire();

        void release(int fd);
 
};