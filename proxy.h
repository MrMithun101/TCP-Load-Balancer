#pragma once

class Proxy
{
    public:
        // Returns true if the backend connection is still healthy and can be reused
        static bool forward(int client_fd, int backend_fd);
};