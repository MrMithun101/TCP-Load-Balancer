#pragma once
#include <utility>

// Callbacks must not throw. Stack unwinding releases reservations and records outcomes.
template <class F>
class ScopeExit {
public:
    explicit ScopeExit(F action) : action_(std::move(action)) {}
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ~ScopeExit() noexcept { action_(); }
private:
    F action_;
};

template <class F>
ScopeExit<F> on_scope_exit(F action) { return ScopeExit<F>(std::move(action)); }
