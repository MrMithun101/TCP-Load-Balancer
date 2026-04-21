#include <iostream>
#include "thread_pool.h"
#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>

ThreadPool::ThreadPool(size_t num_thread) : stop_(false) { //Constructor

    // Loop to Create New Worker Threads

    for (int i = 0; i < num_thread; i++){
        workers_.emplace_back([this](){
            while (true) {
                std::function<void()> task; // Variable to hold the task to be executed
                {
                    std::unique_lock<std::mutex> lock(queue_mutex_);
                    condition_.wait(lock, [this] {
                        return stop_ || !tasks_.empty();
                    });
                    if (stop_ && tasks_.empty()) return;
                    task = std::move(tasks_.front());  // assign here
                    tasks_.pop();
                } // lock releases here
                task(); // use here — still in scope
                }
            });
        }
    }
// Method to add a new task to the thread pool
void ThreadPool::enqueue(std::function<void()> task)
{
   {
       std::unique_lock<std::mutex> lock(queue_mutex_); // Lock the mutex to access the task queue
       if (stop_){ 
        std::cerr<< "Stopped because Thread Pool Stopped" << std::endl;
       }
       tasks_.emplace(std::move(task)); // Add the new task to the task queue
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


