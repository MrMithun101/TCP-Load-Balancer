#pragma once
#include <vector>
#include <string>
#include <atomic>
#include <utility>
#include "connection_pool.h"
#include <memory>

class Listener 
{
    public:
        Listener(int port, std::string strategy = "round-robin"); // Constructor to initialize the port
        ~Listener(); // Destructor to clean up resources
        void run(); // Method to start accepting connections

    private:
        int port_; 
        int server_fd_; 
        void setup_socket(); 
        std::vector<std::pair<std::string, int>> backends_;
        std::atomic<int> counter_;
        std::vector<int> connection_counts_;
        std::mutex counts_mutex_;
        std::string strategy_;
        std::vector<std::unique_ptr<ConnectionPool>> pools_;

};