#include <iostream>
#include <sys/select.h>
#include <cerrno>
#include <cstring>
#include <unistd.h>
#include "proxy.h"

void Proxy::forward(int client_fd, int backend_fd)
{
    while (true){
        // Set up the file descriptor set for select
        fd_set read_fds; // Set of file descriptors to monitor for reading
        FD_ZERO(&read_fds); // Clear the set of file descriptors
        FD_SET(client_fd, &read_fds); // Add client file descriptor to the set
        FD_SET(backend_fd, &read_fds); // Add backend file descriptor to the set   
        
        int select_fd = select(std::max(client_fd, backend_fd) + 1, &read_fds, NULL, NULL, NULL); // Wait for data to be available on either file descriptor
        if (select_fd == -1){
            std::cerr << "Error in select: " << strerror(errno) << std::endl;
            break; // Exit the loop on error
        }


        char buffer[1024]; // Buffer to hold data
        ssize_t bytes_read; // Variable to store the number of bytes read

        // Forward data from client to backend
        if (FD_ISSET(client_fd, &read_fds)){
            bytes_read = read(client_fd, buffer,sizeof(buffer));
            if (bytes_read <= 0){
                std::cerr<< "Client Disconnected: " <<std::endl;
                break; // Exit the loop on error or if the client has closed the connection
            }
                ssize_t bytes_written = 0; // Variable that stores number of bytes written
                while (bytes_written < bytes_read){
                    ssize_t result = write(backend_fd, buffer + bytes_written, bytes_read - bytes_written);
                    if (result == -1){
                        std::cerr << "Error writing to backend: " << strerror(errno) << std::endl;
                        goto done;
                    }
                    bytes_written += result;
            }
        
        }

        // Forward data from backend to client

        if (FD_ISSET(backend_fd, &read_fds)){
            bytes_read = read(backend_fd, buffer,sizeof(buffer));
            if (bytes_read <= 0){
                std::cerr<< "Backend Disconnected: " <<std::endl;
                break; // Exit the loop on error or if the backend has closed the connection
            }
                ssize_t bytes_written = 0; // Variable that stores number of bytes written
                while (bytes_written < bytes_read){
                    ssize_t result = write(client_fd, buffer + bytes_written, bytes_read - bytes_written);
                    if (result == -1){
                        std::cerr << "Error writing to client: " << strerror(errno) << std::endl;
                        goto done;
                    }
                    bytes_written += result;
                }
            }
        }
    done:;
    }