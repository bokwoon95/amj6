#pragma once

#include "safe/safe.hpp"

#include <uv.h>

#include <array>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
#include <source_location>
#include <utility>

namespace amj::safe2 {
namespace safe = amj::safe;

class Borrower {
public:
    Borrower() noexcept : previous(this), next(this) {}

    Borrower(Borrower& previous, std::source_location sourceLocation) noexcept
        : previous(&previous), next(previous.next), sourceLocation(sourceLocation) {
        this->previous->next = this;
        next->previous = this;
    }

    ~Borrower() noexcept {
        reset();
    }
    Borrower(const Borrower&) = delete;
    Borrower& operator=(const Borrower&) = delete;
    Borrower(Borrower&& other) noexcept : Borrower() {
        *this = std::move(other);
    }
    Borrower& operator=(Borrower&& other) noexcept {
        if (this != &other) {
            reset();
            sourceLocation = other.sourceLocation;
            if (!other.empty()) {
                previous = other.previous;
                next = other.next;
                previous->next = this;
                next->previous = this;
                other.previous = &other;
                other.next = &other;
            }
        }
        return *this;
    }

    void reset() noexcept {
        previous->next = next;
        next->previous = previous;
        previous = this;
        next = this;
    }

    [[nodiscard]] bool empty() const noexcept {
        return next == this;
    }

    void checkEmpty(std::source_location sourceLocation) const noexcept {
        if (empty()) {
            return;
        }
        safe::print(std::cerr, std::to_array<safe::PrintArg>({sourceLocation,
                                   ": close with outstanding borrowers:\n"}));
        for (const Borrower* borrower = next; borrower != this; borrower = borrower->next) {
            safe::print(std::cerr,
                std::to_array<safe::PrintArg>({"- ", borrower->sourceLocation, "\n"}));
        }
        safe::printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }

private:
    Borrower* previous = nullptr;
    Borrower* next = nullptr;
    std::source_location sourceLocation = {};
};

// Runtime lifetime tracking; does not own or destroy the resource.
// Lifetime operations, active borrows, and Weak::lock() are sequence-confined.
// Distinct weak handles can be copied or destroyed elsewhere after safe publication.
template <typename Pointer> class Lifetime {
public:
    // The owner must close this lifetime before destroying or replacing the pointee.
    explicit Lifetime(Pointer resource) noexcept : resource(resource) {}

    ~Lifetime() noexcept {
        close();
    }
    Lifetime(const Lifetime&) = delete;
    Lifetime& operator=(const Lifetime&) = delete;
    Lifetime(Lifetime&&) = delete;
    Lifetime& operator=(Lifetime&&) = delete;

    [[nodiscard]] Pointer get() const noexcept {
        return resource;
    }

    [[nodiscard]] Borrower addBorrower(std::source_location sourceLocation) noexcept {
        if (resource == nullptr) {
            std::terminate();
        }
        return Borrower(borrowers, sourceLocation);
    }

    // Only the first weak() allocates. If allocation fails, nothing was published.
    [[nodiscard]] std::shared_ptr<Lifetime* const> weakFlag() {
        if (resource == nullptr) {
            std::terminate();
        }
        if (flag == nullptr) {
            flag = std::make_shared<Lifetime*>(this);
        }
        return flag;
    }

    void close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        borrowers.checkEmpty(sourceLocation);
        resource = nullptr;
        if (flag != nullptr) {
            *flag = nullptr;
            flag.reset();
        }
    }

private:
    Pointer resource = nullptr;
    Borrower borrowers = {};
    // Shared ownership of the pointer slot, not of the lifetime it points to.
    std::shared_ptr<Lifetime*> flag = nullptr;
};

template <typename T> class Weak;

// A null lifetime means the handle has no registered borrower.
template <typename T> class Borrowed {
public:
    Borrowed() noexcept = default;

    Borrowed(Lifetime<decltype(std::declval<const T&>().get())>& lifetime,
        std::source_location sourceLocation) noexcept
        : lifetime(&lifetime), borrower(lifetime.addBorrower(sourceLocation)) {}

    ~Borrowed() noexcept = default;
    Borrowed(const Borrowed&) = delete;
    Borrowed& operator=(const Borrowed&) = delete;
    Borrowed(Borrowed&& other) noexcept
        : lifetime(std::exchange(other.lifetime, nullptr)), borrower(std::move(other.borrower)) {}
    Borrowed& operator=(Borrowed&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        borrower = std::move(other.borrower);
        lifetime = std::exchange(other.lifetime, nullptr);
        return *this;
    }

    void reset() noexcept {
        borrower.reset();
        lifetime = nullptr;
    }

    explicit operator bool() const noexcept {
        return lifetime != nullptr;
    }
    [[nodiscard]] decltype(std::declval<const T&>().get()) get() const noexcept {
        if (lifetime == nullptr) {
            std::terminate();
        }
        return lifetime->get();
    }
    [[nodiscard]] Borrowed
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (lifetime == nullptr) {
            std::terminate();
        }
        return Borrowed(*lifetime, sourceLocation);
    }
    [[nodiscard]] Weak<T> weak() const {
        if (lifetime == nullptr) {
            std::terminate();
        }
        return Weak<T>(*lifetime);
    }

private:
    Lifetime<decltype(std::declval<const T&>().get())>* lifetime = nullptr;
    Borrower borrower = {};
};

template <typename T> class Weak {
public:
    Weak() noexcept = default;
    explicit Weak(Lifetime<decltype(std::declval<const T&>().get())>& lifetime)
        : flag(lifetime.weakFlag()) {}

    [[nodiscard]] std::optional<Borrowed<T>>
    lock(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (flag == nullptr || *flag == nullptr) {
            return std::nullopt;
        }
        return Borrowed<T>(**flag, sourceLocation);
    }
    void reset() noexcept {
        flag.reset();
    }

private:
    std::shared_ptr<Lifetime<decltype(std::declval<const T&>().get())>* const> flag = nullptr;
};

// Sequence-confined owner. Drain timer close callbacks before closing the loop.
class UvLoop {
public:
    [[nodiscard]] uv_loop_t* get() const noexcept {
        if (state == nullptr) {
            std::terminate();
        }
        return &state->nativeHandle;
    }

    [[nodiscard]] static std::expected<UvLoop, int> create() noexcept {
        try {
            std::unique_ptr<State> state = std::make_unique<State>();
            const int status = uv_loop_init(&state->nativeHandle);
            if (status != 0) {
                return std::unexpected(status);
            }
            UvLoop loop;
            loop.state = std::move(state);
            return loop;
        } catch (const std::bad_alloc&) {
            return std::unexpected(static_cast<int>(UV_ENOMEM));
        }
    }

    ~UvLoop() noexcept {
        close();
    }
    UvLoop(const UvLoop&) = delete;
    UvLoop& operator=(const UvLoop&) = delete;
    UvLoop(UvLoop&&) noexcept = default;
    UvLoop& operator=(UvLoop&& other) noexcept {
        if (this != &other) {
            close();
            state = std::move(other.state);
        }
        return *this;
    }

    [[nodiscard]] Borrowed<UvLoop>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (state == nullptr) {
            std::terminate();
        }
        return Borrowed<UvLoop>(state->lifetime, sourceLocation);
    }

    [[nodiscard]] Weak<UvLoop> weak() const {
        if (state == nullptr) {
            std::terminate();
        }
        return Weak<UvLoop>(state->lifetime);
    }

    void close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return;
        }
        state->lifetime.close(sourceLocation);
        const int status = uv_loop_close(&state->nativeHandle);
        if (status != 0) {
            safe::print(std::cerr, std::to_array<safe::PrintArg>({sourceLocation,
                                       ": uv_loop_close: ", uv_strerror(status), "\n"}));
            safe::printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        state.reset();
    }

private:
    UvLoop() noexcept = default;
    struct State {
        uv_loop_t nativeHandle = {};
        Lifetime<uv_loop_t*> lifetime = Lifetime<uv_loop_t*>(&nativeHandle);
    };
    std::unique_ptr<State> state = nullptr;
};

// Use the timer on the loop thread. Callers may start/stop its borrowed native
// handle but must not close it. Its loop borrow survives until the close callback.
class UvTimerHandle {
public:
    [[nodiscard]] uv_timer_t* get() const noexcept {
        if (state == nullptr) {
            std::terminate();
        }
        return &state->nativeHandle;
    }

    [[nodiscard]] static std::expected<UvTimerHandle, int>
    create(Borrowed<UvLoop> uvLoop) noexcept {
        if (!uvLoop) {
            return std::unexpected(static_cast<int>(UV_EINVAL));
        }
        try {
            std::unique_ptr<State> state = std::make_unique<State>();
            state->uvLoop = std::move(uvLoop);
            const int status = uv_timer_init(state->uvLoop.get(), &state->nativeHandle);
            if (status != 0) {
                return std::unexpected(status);
            }
            UvTimerHandle timer;
            timer.state = std::move(state);
            return timer;
        } catch (const std::bad_alloc&) {
            return std::unexpected(static_cast<int>(UV_ENOMEM));
        }
    }

    ~UvTimerHandle() noexcept {
        close();
    }
    UvTimerHandle(const UvTimerHandle&) = delete;
    UvTimerHandle& operator=(const UvTimerHandle&) = delete;
    UvTimerHandle(UvTimerHandle&&) noexcept = default;
    UvTimerHandle& operator=(UvTimerHandle&& other) noexcept {
        if (this != &other) {
            close();
            state = std::move(other.state);
        }
        return *this;
    }

    [[nodiscard]] Borrowed<UvTimerHandle>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (state == nullptr) {
            std::terminate();
        }
        return Borrowed<UvTimerHandle>(state->lifetime, sourceLocation);
    }

    [[nodiscard]] Weak<UvTimerHandle> weak() const {
        if (state == nullptr) {
            std::terminate();
        }
        return Weak<UvTimerHandle>(state->lifetime);
    }

    void close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return;
        }
        state->lifetime.close(sourceLocation);
        // libuv accepts concrete handles through its common handle type.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        uv_handle_t* nativeHandle = reinterpret_cast<uv_handle_t*>(&state->nativeHandle);
        nativeHandle->data = state.release();
        uv_close(nativeHandle, [](uv_handle_t* closedHandle) noexcept {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            delete static_cast<State*>(closedHandle->data);
        });
    }

private:
    UvTimerHandle() noexcept = default;
    struct State {
        Borrowed<UvLoop> uvLoop = {};
        uv_timer_t nativeHandle = {};
        Lifetime<uv_timer_t*> lifetime = Lifetime<uv_timer_t*>(&nativeHandle);
    };
    std::unique_ptr<State> state = nullptr;
};

} // namespace amj::safe2
