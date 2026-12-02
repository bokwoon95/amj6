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
    Borrower() noexcept = default;

    ~Borrower() noexcept {
        reset();
    }
    Borrower(const Borrower&) = delete;
    Borrower& operator=(const Borrower&) = delete;
    Borrower(Borrower&& other) noexcept {
        *this = std::move(other);
    }
    Borrower& operator=(Borrower&& other) noexcept {
        if (this != &other) {
            reset();
            previousLink = std::exchange(other.previousLink, nullptr);
            next = std::exchange(other.next, nullptr);
            sourceLocation = other.sourceLocation;
            if (previousLink != nullptr) {
                *previousLink = this;
            }
            if (next != nullptr) {
                next->previousLink = &next;
            }
        }
        return *this;
    }

    void reset() noexcept {
        if (previousLink != nullptr) {
            *previousLink = next;
            if (next != nullptr) {
                next->previousLink = previousLink;
            }
            previousLink = nullptr;
            next = nullptr;
        }
    }

private:
    friend class BorrowerList;
    Borrower(Borrower*& first, std::source_location sourceLocation) noexcept
        : previousLink(&first), next(first), sourceLocation(sourceLocation) {
        if (next != nullptr) {
            next->previousLink = &next;
        }
        first = this;
    }

    // Address of list.first or of the preceding node's next field.
    Borrower** previousLink = nullptr;
    Borrower* next = nullptr;
    std::source_location sourceLocation = {};
};

class BorrowerList {
public:
    BorrowerList() noexcept = default;
    ~BorrowerList() noexcept {
        checkEmpty(std::source_location::current());
    }
    BorrowerList(const BorrowerList&) = delete;
    BorrowerList& operator=(const BorrowerList&) = delete;
    BorrowerList(BorrowerList&&) = delete;
    BorrowerList& operator=(BorrowerList&&) = delete;

    [[nodiscard]] Borrower add(std::source_location sourceLocation) noexcept {
        return Borrower(first, sourceLocation);
    }

    void checkEmpty(std::source_location sourceLocation) const noexcept {
        if (first == nullptr) {
            return;
        }
        safe::print(std::cerr, std::to_array<safe::PrintArg>({sourceLocation,
                                   ": close with outstanding borrowers:\n"}));
        for (const Borrower* borrower = first; borrower != nullptr; borrower = borrower->next) {
            safe::print(std::cerr,
                std::to_array<safe::PrintArg>({"- ", borrower->sourceLocation, "\n"}));
        }
        safe::printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }

private:
    Borrower* first = nullptr;
};

// Source operations, active borrows, and Weak::lock() are sequence-confined.
// Distinct weak handles can be copied or destroyed elsewhere after safe publication.
template <typename Pointer> class BorrowSource {
public:
    // The owner must close this source before destroying or replacing the pointee.
    explicit BorrowSource(Pointer resource) noexcept : resource(resource) {}

    ~BorrowSource() noexcept {
        close();
    }
    BorrowSource(const BorrowSource&) = delete;
    BorrowSource& operator=(const BorrowSource&) = delete;
    BorrowSource(BorrowSource&&) = delete;
    BorrowSource& operator=(BorrowSource&&) = delete;

    [[nodiscard]] Pointer get() const noexcept {
        return resource;
    }

    [[nodiscard]] Borrower addBorrower(std::source_location sourceLocation) noexcept {
        if (resource == nullptr) {
            std::terminate();
        }
        return borrowers.add(sourceLocation);
    }

    // Only the first weak() allocates. If allocation fails, nothing was published.
    [[nodiscard]] std::shared_ptr<BorrowSource* const> weakFlag() {
        if (resource == nullptr) {
            std::terminate();
        }
        if (flag == nullptr) {
            flag = std::make_shared<BorrowSource*>(this);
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
    BorrowerList borrowers = {};
    // Shared ownership of the pointer slot, not of the source it points to.
    std::shared_ptr<BorrowSource*> flag = nullptr;
};

template <typename T> class Weak;

// A null source means the handle has no registered borrower.
template <typename T> class Borrowed {
public:
    Borrowed() noexcept = default;

    Borrowed(BorrowSource<decltype(std::declval<const T&>().get())>& source,
        std::source_location sourceLocation) noexcept
        : source(&source), borrower(source.addBorrower(sourceLocation)) {}

    ~Borrowed() noexcept = default;
    Borrowed(const Borrowed&) = delete;
    Borrowed& operator=(const Borrowed&) = delete;
    Borrowed(Borrowed&& other) noexcept
        : source(std::exchange(other.source, nullptr)), borrower(std::move(other.borrower)) {}
    Borrowed& operator=(Borrowed&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        borrower = std::move(other.borrower);
        source = std::exchange(other.source, nullptr);
        return *this;
    }

    void reset() noexcept {
        borrower.reset();
        source = nullptr;
    }

    explicit operator bool() const noexcept {
        return source != nullptr;
    }
    [[nodiscard]] decltype(std::declval<const T&>().get()) get() const noexcept {
        if (source == nullptr) {
            std::terminate();
        }
        return source->get();
    }
    [[nodiscard]] Borrowed
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (source == nullptr) {
            std::terminate();
        }
        return Borrowed(*source, sourceLocation);
    }
    [[nodiscard]] Weak<T> weak() const {
        if (source == nullptr) {
            std::terminate();
        }
        return Weak<T>(*source);
    }

private:
    BorrowSource<decltype(std::declval<const T&>().get())>* source = nullptr;
    Borrower borrower = {};
};

template <typename T> class Weak {
public:
    Weak() noexcept = default;
    explicit Weak(BorrowSource<decltype(std::declval<const T&>().get())>& source)
        : flag(source.weakFlag()) {}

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
    std::shared_ptr<BorrowSource<decltype(std::declval<const T&>().get())>* const> flag = nullptr;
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
        return Borrowed<UvLoop>(state->source, sourceLocation);
    }

    [[nodiscard]] Weak<UvLoop> weak() const {
        if (state == nullptr) {
            std::terminate();
        }
        return Weak<UvLoop>(state->source);
    }

    void close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return;
        }
        state->source.close(sourceLocation);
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
        BorrowSource<uv_loop_t*> source = BorrowSource<uv_loop_t*>(&nativeHandle);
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
        return Borrowed<UvTimerHandle>(state->source, sourceLocation);
    }

    [[nodiscard]] Weak<UvTimerHandle> weak() const {
        if (state == nullptr) {
            std::terminate();
        }
        return Weak<UvTimerHandle>(state->source);
    }

    void close(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (state == nullptr) {
            return;
        }
        state->source.close(sourceLocation);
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
        BorrowSource<uv_timer_t*> source = BorrowSource<uv_timer_t*>(&nativeHandle);
    };
    std::unique_ptr<State> state = nullptr;
};

} // namespace amj::safe2
