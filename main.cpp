#include <iostream>
#include "listener.h"

int main(int argc, char* argv[]) {
    std::string strategy = "round-robin";
    if (argc > 1) {
        strategy = argv[1];
    }
    std::cout << "TCP Load Balancer Starting..." << std::endl;
    Listener listener(8080, strategy);
    listener.run();
    return 0;
}