#pragma once

#include <iostream>
#include "thread_pool.h"
#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>


class ThreadPool
{
    public:
        ThreadPool(size_t num_threads); // Constructor to initialize the thread pool
        ~ThreadPool(); // Destructor to clean up resources
        void enqueue(std::function<void()> task); // Method to add tasks to the queue

    private:
        std::vector<std::thread> workers_; // Vector to hold worker threads
        std::queue<std::function<void()>> tasks_; // Queue to hold tasks
        std::mutex queue_mutex_; // Mutex to protect access to the task queue
        std::condition_variable condition_; // Condition variable to notify worker threads of new tasks
        bool stop_; // Flag to indicate when to stop the thread pool

        
};