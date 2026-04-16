#pragma once

class Proxy
{
    public:
        static void forward(int client_fd, int backend_fd); // Method to forward data between client and backend
};