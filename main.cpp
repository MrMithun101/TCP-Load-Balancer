#include <iostream>
#include "listener.h"

int main()
{
    std::cout<< "TCP Load Balancer Starting..." << std::endl;
    Listener listener(8080);
    listener.run();
    return 0;
};