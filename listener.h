#pragma once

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


};