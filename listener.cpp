#include <iostream>
#include "listener.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <string>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include <atomic>
#include <utility>
#include "proxy.h"
#include "thread_pool.h"

// Constructor to initialize the port and set up the socket
Listener::Listener(int port, std::string strategy) : port_(port), server_fd_(-1), counter_(0), strategy_(strategy) {
    setup_socket();

    backends_.push_back({"127.0.0.1", 9091});
    backends_.push_back({"127.0.0.1", 9092});
    backends_.push_back({"127.0.0.1", 9093});

    connection_counts_.resize(backends_.size()); // creates 3 atomics, all = 0
}

// Destructor to clean up resources
Listener::~Listener() {
    if (server_fd_ >= 0) close(server_fd_);
}

void Listener::setup_socket()
{
    // Create a socket
    server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd_ == -1){
        perror("socket");
        exit(1);
    }

    // Set socket options to allow reuse of the address
    int opt = 1;
    setsockopt(server_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // Bind the socket to the specified port
    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port_);
    
    if (bind(server_fd_, (struct sockaddr *)&address, sizeof(address)) == -1){
        perror("bind");
        exit(1);
    }

    // Listen for incoming connections
    if (listen(server_fd_, 3) == -1){
        perror("listen");
        exit(1);
    }
    std::cout << "Listening on port " << port_ << "..." << std::endl;

}

void Listener::run()
{
    ThreadPool pool(4);

    // Accept incoming connections in a loop
    while (true){
        int connected_socket = accept(server_fd_, NULL, NULL);
        if (connected_socket == -1){
        perror("accept");
        exit(1);
        }
        std::cout << "New Connection Accepted!" << std::endl;

        
        int backend_fd = socket(AF_INET, SOCK_STREAM, 0); // Create a socket for the backend connection
        if (backend_fd == -1){
            perror("socket");
            exit(1);
        }

        struct sockaddr_in address;
        address.sin_family = AF_INET;
        
        int index;
        if (strategy_ == "least-conn"){        
        {
            std::lock_guard<std::mutex> lock(counts_mutex_);
            index = 0;
            for (size_t i = 1; i < connection_counts_.size(); i++) {
                if (connection_counts_[i] < connection_counts_[index]) {
                    index = i;
                }
            }
            connection_counts_[index]++;

        } // lock releases here

    }
    else {
    // round robin
    index = counter_.fetch_add(1) % backends_.size();
}
    

        // Round Robin for Cycling Backends
        auto& backend = backends_[index];
        inet_pton(AF_INET, backend.first.c_str(), &address.sin_addr);
        address.sin_port = htons(backend.second);
        std::cout << "Routing to backend " << index << " port " << backend.second << std::endl;

        if (connect(backend_fd, (struct sockaddr *)&address, sizeof(address)) == -1){
            std::cerr << "Error connecting to backend: " << strerror(errno) << std::endl;
            close(backend_fd);
            close(connected_socket);
            continue; // Skip to the next iteration to accept another connection

        }

        pool.enqueue([this, connected_socket, backend_fd, index]() {
            Proxy::forward(connected_socket, backend_fd);
            {
                std::lock_guard<std::mutex> lock(counts_mutex_);
                connection_counts_[index]--;
            }
            close(backend_fd);
            close(connected_socket);
        });
    }   
}




