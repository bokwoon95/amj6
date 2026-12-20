#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <typeinfo> // IWYU pragma: keep
#include <utility>
#include <variant>

namespace amj::safe {

struct PrintArg {
    explicit(false) PrintArg(std::string_view text) noexcept : value(text) {}

    explicit(false) PrintArg(const char* text) noexcept
        : value(text == nullptr ? std::string_view() : std::string_view(text)) {}

    explicit(false) PrintArg(const std::string& text) noexcept : value(std::string_view(text)) {}

    explicit(false) PrintArg(bool boolean) noexcept : value(boolean) {}

    template <std::signed_integral T>
        requires(sizeof(T) <= sizeof(std::int64_t))
    explicit(false) PrintArg(T number) noexcept : value(static_cast<std::int64_t>(number)) {}

    template <std::unsigned_integral T>
        requires(sizeof(T) <= sizeof(std::uint64_t))
    explicit(false) PrintArg(T number) noexcept : value(static_cast<std::uint64_t>(number)) {}

    template <std::floating_point T>
    explicit(false) PrintArg(T number) noexcept : value(static_cast<long double>(number)) {}

    explicit(false) PrintArg(std::source_location sourceLocation) noexcept
        : value(sourceLocation) {}

    explicit(false) PrintArg(std::error_code errorCode) noexcept : value(errorCode) {}

    void print(std::ostream& out) const;

    std::variant<std::string_view, bool, std::int64_t, std::uint64_t, long double,
        std::source_location, std::error_code>
        value = {};
};

void print(std::ostream& out, std::span<const PrintArg> printArgs) noexcept;

void printStackTrace(std::ostream& out, size_t skip, size_t maxDepth) noexcept;

// A tracker holds the anchor of a circular list. Each active borrow embeds one node.
class Borrower {
public:
    Borrower() noexcept;

    Borrower(std::source_location sourceLocation, Borrower& previous) noexcept;

    ~Borrower() noexcept;
    Borrower(const Borrower&) = delete;
    Borrower& operator=(const Borrower&) = delete;
    Borrower(Borrower&& other) noexcept;
    Borrower& operator=(Borrower&& other) noexcept;

    void reset() noexcept;

    void checkEmpty(std::source_location sourceLocation) const noexcept;

private:
    std::source_location sourceLocation = {};

    Borrower* previous = nullptr;

    Borrower* next = nullptr;
};

template <typename T> class Owned;
template <typename T> class Borrowed;
template <typename T> class WeakOwned;

// Embed as T::borrowTracker. Registration, borrowing through WeakOwned, and
// destruction must be serialized. Distinct WeakOwned handles may be copied or
// dropped on other threads.
template <typename T> class BorrowTracker {
public:
    BorrowTracker() noexcept = default;

    ~BorrowTracker() noexcept {
        if (!closing) {
            close(std::source_location::current());
        }
    }
    BorrowTracker(const BorrowTracker&) = delete;
    BorrowTracker& operator=(const BorrowTracker&) = delete;
    BorrowTracker(BorrowTracker&&) = delete;
    BorrowTracker& operator=(BorrowTracker&&) = delete;

private:
    friend class Owned<T>;
    friend class Borrowed<T>;
    friend class WeakOwned<T>;
    friend T; // Self-managed resources can close before running their own cleanup.

    // Run before native cleanup, even when deletion is deferred to a callback.
    void close(std::source_location sourceLocation) noexcept {
        if (closing) {
            print(std::cerr,
                std::to_array<PrintArg>({sourceLocation, ": reentrant owned resource reset\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        closing = true;
        borrowers.checkEmpty(sourceLocation);
        weakResource.reset();
    }

    [[nodiscard]] Borrower addBorrower(std::source_location sourceLocation) noexcept {
        if (closing) {
            print(std::cerr,
                std::to_array<PrintArg>({sourceLocation, ": borrow during destruction\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrower(sourceLocation, borrowers);
    }

    // Only the first weak reference allocates. The tracker owns the pointer
    // slot, not T. Releasing the slot expires all weak handles.
    [[nodiscard]] std::weak_ptr<T* const> weakPointer(T& resource) {
        if (closing || &resource.borrowTracker != this) {
            std::terminate();
        }
        if (weakResource == nullptr) {
            weakResource = std::make_shared<T*>(&resource);
        }
        return weakResource;
    }

    Borrower borrowers = {};

    std::shared_ptr<T*> weakResource = nullptr;

    bool closing = false;
};

// Moving an owner never moves T. A public T::destroy(std::unique_ptr<T>) may
// defer deletion; otherwise the unique_ptr destroys T synchronously.
template <typename T> class Owned {
public:
    Owned() noexcept = default;

    explicit Owned(std::unique_ptr<T> resource) noexcept : resource(std::move(resource)) {}

    ~Owned() noexcept {
        reset();
    }
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;
    Owned(Owned&&) noexcept = default;
    Owned& operator=(Owned&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        reset();
        resource = std::move(other.resource);
        return *this;
    }

    explicit operator bool() const noexcept {
        return resource != nullptr;
    }

    [[nodiscard]] T& operator*() const noexcept {
        return *get();
    }

    [[nodiscard]] T* operator->() const noexcept {
        return get();
    }

    void reset(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (resource == nullptr) {
            return;
        }
        resource->borrowTracker.close(sourceLocation);
        if constexpr (requires { &T::destroy; }) {
            static_assert(
                std::is_same_v<decltype(&T::destroy), void (*)(std::unique_ptr<T>) noexcept>
            );
            T::destroy(std::move(resource));
        } else {
            static_assert(std::is_nothrow_destructible_v<T>);
            resource.reset();
        }
    }

    [[nodiscard]] T*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": owned handle is empty, closing, or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource.get();
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        return Borrowed<T>(*get(sourceLocation), sourceLocation);
    }

    [[nodiscard]] WeakOwned<T>
    weak(std::source_location sourceLocation = std::source_location::current()) const {
        return WeakOwned<T>(*get(sourceLocation));
    }

private:
    std::unique_ptr<T> resource = nullptr;
};

template <typename T> class Borrowed {
public:
    Borrowed() noexcept = default;

    Borrowed(T& resource, std::source_location sourceLocation) noexcept
        : borrower(resource.borrowTracker.addBorrower(sourceLocation)), resource(&resource) {}

    ~Borrowed() = default;
    Borrowed(const Borrowed&) = delete;
    Borrowed& operator=(const Borrowed&) = delete;
    Borrowed(Borrowed&& other) noexcept
        : borrower(std::move(other.borrower)), resource(std::exchange(other.resource, nullptr)) {}
    Borrowed& operator=(Borrowed&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        borrower = std::move(other.borrower);
        resource = std::exchange(other.resource, nullptr);
        return *this;
    }

    explicit operator bool() const noexcept {
        return resource != nullptr;
    }

    [[nodiscard]] T& operator*() const noexcept {
        return *get();
    }

    [[nodiscard]] T* operator->() const noexcept {
        return get();
    }

    void reset() noexcept {
        borrower.reset();
        resource = nullptr;
    }

    [[nodiscard]] T*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource;
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        return Borrowed<T>(*get(sourceLocation), sourceLocation);
    }

    [[nodiscard]] WeakOwned<T>
    weak(std::source_location sourceLocation = std::source_location::current()) const {
        return WeakOwned<T>(*get(sourceLocation));
    }

private:
    Borrower borrower = {};

    T* resource = nullptr;
};

template <typename T> class WeakOwned {
public:
    WeakOwned() noexcept = default;

    explicit WeakOwned(T& resource) : weakResource(resource.borrowTracker.weakPointer(resource)) {}

    void reset() noexcept {
        weakResource.reset();
    }

    // Returns an empty borrow if the resource has expired. Does not acquire ownership.
    [[nodiscard]] Borrowed<T> tryBorrow(
        std::source_location sourceLocation = std::source_location::current()
    ) const noexcept {
        const std::shared_ptr<T* const> resourceSlot = weakResource.lock();
        if (resourceSlot == nullptr) {
            return {};
        }
        return Borrowed<T>(**resourceSlot, sourceLocation);
    }

private:
    std::weak_ptr<T* const> weakResource = {};
};

class Any {
public:
    Any() noexcept = default;

    template <typename T>
    explicit Any(T value) : state(std::make_unique<TypedState<T>>(std::move(value))) {
        static_assert(std::is_nothrow_move_constructible_v<T>,
            "Any payloads must be nothrow move-constructible");

        static_assert(std::is_nothrow_destructible_v<T>,
            "Any payloads must be nothrow destructible");
    }

    ~Any() = default;
    Any(const Any&) = delete;
    Any& operator=(const Any&) = delete;
    Any(Any&&) noexcept = default;
    Any& operator=(Any&&) noexcept = default;

    [[nodiscard]] bool hasValue() const noexcept {
        return state != nullptr;
    }

    template <typename T> [[nodiscard]] T& cast() noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": Any.cast: storage is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        TypedState<T>* typedState = dynamic_cast<TypedState<T>*>(state.get());
        if (typedState == nullptr) {
            const State* actualState = state.get();
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(), ": Any.cast: got ",
                    typeid(*actualState).name(), ", want ", typeid(TypedState<T>).name(), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return typedState->value;
    }

    template <typename T> [[nodiscard]] const T& cast() const noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": Any.cast: storage is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        const TypedState<T>* typedState = dynamic_cast<const TypedState<T>*>(state.get());
        if (typedState == nullptr) {
            const State* actualState = state.get();
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(), ": Any.cast: got ",
                    typeid(*actualState).name(), ", want ", typeid(TypedState<T>).name(), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return typedState->value;
    }

private:
    struct State {
        State() = default;

        virtual ~State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        State(State&&) = delete;
        State& operator=(State&&) = delete;
    };

    template <typename T> struct TypedState : State {
        explicit TypedState(T value) noexcept : value(std::move(value)) {}

        T value = {};
    };

    std::unique_ptr<State> state = nullptr;
};

template <typename Cleanup> class [[nodiscard]] ScopeExit {
    static_assert(std::is_nothrow_move_constructible_v<Cleanup>,
        "ScopeExit cleanup must be nothrow move-constructible");

    static_assert(std::is_nothrow_invocable_v<Cleanup&>, "ScopeExit cleanup must not throw");

    static_assert(std::is_nothrow_destructible_v<Cleanup>,
        "ScopeExit cleanup must be nothrow destructible");

public:
    explicit ScopeExit(Cleanup&& cleanup) noexcept : cleanup(std::move(cleanup)), active(true) {}

    ~ScopeExit() noexcept {
        if (active) {
            cleanup();
        }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit(ScopeExit&& other) noexcept
        : cleanup(std::move(other.cleanup)), active(std::exchange(other.active, false)) {}
    ScopeExit& operator=(ScopeExit&&) = delete;

    void release() noexcept {
        active = false;
    }

private:
    Cleanup cleanup = {};

    bool active = false;
};

template <typename Cleanup> ScopeExit(Cleanup) -> ScopeExit<Cleanup>;

} // namespace amj::safe
