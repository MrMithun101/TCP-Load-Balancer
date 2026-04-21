#pragma once
#include <vector>
#include <string>
#include <atomic>
#include <utility>

class Listener 
{
    public:
        Listener(int port); // Constructor to initialize the port
        ~Listener(); // Destructor to clean up resources
        void run(); // Method to start accepting connections

    private:
        int port_; 
        int server_fd_; 
        void setup_socket(); 
        std::vector<std::pair<std::string, int>> backends_;
        std::atomic<int> counter_;

};