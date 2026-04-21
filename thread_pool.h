#pragma once

#include <iostream>
#include "thread_pool.h"
#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>

// Declare Class
class ThreadPool
{
    // Public
    public:
        ThreadPool(size_t num_threads); // Initialize Constructor
        void enqueue(std::function<void()> task);
        ~ThreadPool(); // Destructor

    // Private
    private:
        std::queue<std::function<void()>> tasks_;
        std::vector<std::thread> workers_;
        std::mutex queue_mutex_;
        std::condition_variable condition_;
        bool stop_;
    
    
};