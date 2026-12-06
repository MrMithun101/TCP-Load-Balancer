#pragma once
#include <atomic>
#include <functional>
#include <string>

class AdminServer {
public:
    AdminServer(int listener, const std::atomic<bool>& stopping,
                std::function<std::string()> metrics, std::function<bool()> ready);
    void run();
private:
    int listener_;
    const std::atomic<bool>& stopping_; // Shared shutdown flag; joining the service controls resource lifetime.
    std::function<std::string()> metrics_;
    std::function<bool()> ready_;
};
