#include <iostream>
#include "thread_pool.h"
#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>

ThreadPool::ThreadPool(size_t num_threads) : stop_(false){
    for (size_t i = 0; i < num_threads; i++){
        workers_.emplace_back([this]{
            while (true){
                std::function<void()> task; // Variable to hold the task to be executed
                {
                    std::unique_lock<std::mutex> lock(queue_mutex_); // Lock the mutex to access the task queue
                    condition_.wait(lock, [this]{ return stop_ || !tasks_.empty(); }); // Wait until there are tasks to execute or the thread pool is stopping
                    if (stop_ && tasks_.empty()) return; // Exit the thread if the thread pool is stopping and there are no tasks left
                    task = std::move(tasks_.front()); // Get the next task from the queue
                    tasks_.pop(); // Remove the task from the queue
                }
                task(); // Execute the task outside of the lock
        }
    });
}
}

void ThreadPool::enqueue(std::function<void()> task)
{
    {
        std::unique_lock<std::mutex> lock(queue_mutex_); // Lock the mutex to access the task queue
        if (stop_) throw std::runtime_error("Enqueue on stopped ThreadPool"); // Throw an error if the thread pool is stopping
        tasks_.emplace(std::move(task)); // Add the task to the queue
    }
    condition_.notify_one(); // Notify one worker thread that there is a new task to execute
}

// Destructor to clean up resources
ThreadPool::~ThreadPool()
{
    {
        std::unique_lock<std::mutex> lock(queue_mutex_); // Lock the mutex to access the task queue
        stop_ = true; // Set the stop flag to true to indicate that the thread pool is stopping
    }
    condition_.notify_all(); // Notify all worker threads to wake up and check the stop flag
    for (std::thread &worker : workers_) worker.join(); // Join all worker threads to ensure they have finished executing
}