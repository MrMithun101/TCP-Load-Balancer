#include <iostream>
#include "listener.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include "proxy.h"
#include <sys/epoll.h>

// Constructor to initialize the port and set up the socket
Listener::Listener(int port) : port_(port), server_fd_(-1) {
    setup_socket();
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
    int epoll_fd = epoll_create1(0); // Create an epoll instance
    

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
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        address.sin_port = htons(9090); // Connect to backend on port 9090

        if (connect(backend_fd, (struct sockaddr *)&address, sizeof(address)) == -1){
            std::cerr << "Error connecting to backend: " << std::endl;
            close(backend_fd);
            close(connected_socket);
            continue; // Skip to the next iteration to accept another connection

        }

        Proxy::forward(connected_socket, backend_fd); // Forward data between client and backend
        
        close(backend_fd);        
        close(connected_socket);
    }
}



