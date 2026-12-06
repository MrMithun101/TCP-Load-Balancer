#pragma once
#include "config.h"
#include "network.h"
#include <atomic>

// Fresh plaintext HTTP health connections never use application pools, routing, quotas, or request metrics.
bool http_health_probe(const Config& config, const Endpoint& endpoint, const sockaddr_in& address,
                       const std::atomic<bool>& stopping, Socket (*connector)(const sockaddr_in&, int));
