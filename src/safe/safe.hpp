#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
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

// Runs cleanup at scope exit, including return and exception unwinding, unless
// release() is called. Stores the callable directly without allocating. Pass a
// temporary callable or explicitly move one in; moving and invoking it must not
// throw, so acquiring or transferring the cleanup obligation cannot fail.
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

struct PrintArg {
    PrintArg(std::string_view text) noexcept : value(text) {}

    PrintArg(const char* text) noexcept
        : value(text == nullptr ? std::string_view() : std::string_view(text)) {}

    PrintArg(const std::string& text) noexcept : value(std::string_view(text)) {}

    PrintArg(bool boolean) noexcept : value(boolean) {}

    template <std::signed_integral T>
        requires(sizeof(T) <= sizeof(std::int64_t))
    PrintArg(T number) noexcept : value(static_cast<std::int64_t>(number)) {}

    template <std::unsigned_integral T>
        requires(sizeof(T) <= sizeof(std::uint64_t))
    PrintArg(T number) noexcept : value(static_cast<std::uint64_t>(number)) {}

    template <std::floating_point T>
    PrintArg(T number) noexcept : value(static_cast<long double>(number)) {}

    PrintArg(std::source_location sourceLocation) noexcept : value(sourceLocation) {}

    PrintArg(std::error_code errorCode) noexcept : value(errorCode) {}

    void print(std::ostream& out) const;

    const std::variant<std::string_view, bool, std::int64_t, std::uint64_t, long double,
        std::source_location, std::error_code>
        value = {};
};

void print(std::ostream& out, std::span<const PrintArg> printArgs) noexcept;

void printStackTrace(std::ostream& out, size_t skip, size_t maxDepth) noexcept;

// Owns its payload, not the pointee of a raw-pointer payload. cast() checks only
// the stored type, terminating on empty/mismatched storage; it cannot validate a
// raw pointer's lifetime. Native callbacks must establish that an incoming void*
// points to live Any storage before casting it. Payload moves/destruction must
// not throw. Construction may allocate/throw; assign() instead reports allocation
// failure without replacing the existing payload.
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

    template <typename T> [[nodiscard]] std::error_code assign(T value) noexcept {
        static_assert(std::is_nothrow_move_constructible_v<T>,
            "Any payloads must be nothrow move-constructible");
        static_assert(std::is_nothrow_destructible_v<T>,
            "Any payloads must be nothrow destructible");
        try {
            std::unique_ptr<State> replacement = std::make_unique<TypedState<T>>(std::move(value));
            state = std::move(replacement);
            return {};
        } catch (const std::bad_alloc&) {
            return std::make_error_code(std::errc::not_enough_memory);
        }
    }

private:
    struct State {
        virtual ~State() = default;
    };
    template <typename T> struct TypedState : State {
        TypedState(T value) noexcept : value(std::move(value)) {}
        T value = {};
    };
    std::unique_ptr<State> state = nullptr;
};

class Borrower {
    struct Iterator {
        const Borrower* current = nullptr;
        const Borrower& operator*() const noexcept {
            return *current;
        }
        Iterator& operator++() noexcept {
            current = current->next;
            return *this;
        }
        bool operator==(const Iterator& other) const noexcept {
            return current == other.current;
        }
    };

public:
    Borrower() noexcept : previous(this), next(this) {}

    Borrower(std::source_location sourceLocation, Borrower& previous) noexcept
        : sourceLocation(sourceLocation), previous(&previous), next(previous.next) {
        this->previous->next = this;
        next->previous = this;
    }

    ~Borrower() {
        previous->next = next;
        next->previous = previous;
    }

    Borrower(const Borrower&) = delete;

    Borrower& operator=(const Borrower&) = delete;

    Borrower(Borrower&& other) noexcept : sourceLocation(other.sourceLocation) {
        if (other.next == &other) {
            previous = this;
            next = this;
        } else {
            previous = other.previous;
            next = other.next;
            previous->next = this;
            next->previous = this;
            other.previous = &other;
            other.next = &other;
        }
    }

    Borrower& operator=(Borrower&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        previous->next = next;
        next->previous = previous;
        sourceLocation = other.sourceLocation;
        if (other.empty()) {
            previous = this;
            next = this;
        } else {
            previous = other.previous;
            next = other.next;
            previous->next = this;
            next->previous = this;
            other.previous = &other;
            other.next = &other;
        }
        return *this;
    }

    void reset() noexcept {
        previous->next = next;
        next->previous = previous;
        previous = this;
        next = this;
    }

    [[nodiscard]] std::source_location getSourceLocation() const noexcept {
        return sourceLocation;
    }

    [[nodiscard]] bool empty() const noexcept {
        return next == this;
    }

    [[nodiscard]] Iterator begin() const noexcept {
        return Iterator{
            .current = next,
        };
    }

    [[nodiscard]] Iterator end() const noexcept {
        return Iterator{
            .current = this,
        };
    }

private:
    std::source_location sourceLocation = {};
    Borrower* previous = nullptr;
    Borrower* next = nullptr;
};

// Tracks access without extending ownership. The owner must outlive every borrow;
// resetting/destroying an owner with outstanding borrows terminates. Access through
// get(), ->, or * also terminates when empty/moved-from; use bool to test presence.
// Tracking does not protect escaped raw pointers/views, container invalidation,
// external string_view/span storage, or data races. Do not retain a derived pointer
// or view beyond the borrow that justifies it. Callers must serialize registration changes.
template <typename T> class Borrowed {
public:
    Borrowed() = default;

    Borrowed(std::source_location sourceLocation, Borrower& previous, T* resource) noexcept
        : borrower(sourceLocation, previous), resource(resource) {}

    ~Borrowed() = default;

    Borrowed(const Borrowed&) = delete;

    Borrowed& operator=(const Borrowed&) = delete;

    Borrowed(Borrowed&& other) noexcept
        : borrower(std::move(other.borrower)), resource(other.resource) {}

    Borrowed& operator=(Borrowed&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        borrower = std::move(other.borrower);
        resource = other.resource;
        return *this;
    }

    explicit operator bool() const noexcept {
        return !borrower.empty();
    }

    void reset() noexcept {
        borrower.reset();
        resource = nullptr;
    }

    [[nodiscard]] T* operator->() const noexcept {
        return get();
    }

    [[nodiscard]] T& operator*() const noexcept {
        return *get();
    }

    [[nodiscard]] T*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty() || resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource;
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty() || resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrowed<T>(sourceLocation, borrower, resource);
    }

private:
    mutable Borrower borrower = {};
    T* resource = nullptr;
};

template <typename T> class Weak;

// Owns a stable object and separate stable lifetime state. Resource::close(Resource*)
// may consume the allocation synchronously or defer its destruction; it must not throw.
// Types without that customization are deleted normally. An optional void shutdown()
// noexcept hook first stops registrations and releases internal borrows without
// destroying the object. It must be idempotent and safe after partial initialization.
// Resource types are not themselves owners: construct native resources through
// their factories and keep them in Owned. Allocating owner constructors can throw;
// failed adoption still invokes custom cleanup. shutdown() cannot justify freeing
// external borrowers: they are checked after internal registrations are stopped.
// Moves preserve object addresses. get(), ->, and * terminate when empty/moved-from.
template <typename T> class Owned {
private:
    // Only metadata is shared: the resource remains exclusively owned. Weak
    // references observe this state without registering borrowers.
    struct State {
        T* resource = nullptr;
        mutable Borrower borrowers = {};
        bool closing = false;
    };

    // Weak needs lifetime state access without exposing it publicly.
    friend class Weak<T>;

public:
    Owned() noexcept = default;

    explicit Owned(T resource) : Owned(std::make_unique<T>(std::move(resource))) {}

    explicit Owned(std::unique_ptr<T> resource) : resource(std::move(resource)) {
        try {
            if (this->resource != nullptr) {
                state = std::make_shared<State>();
                state->resource = this->resource.get();
            }
        } catch (...) {
            // This constructor has not completed, so ~Owned will not run.
            // Custom resources still need shutdown and consuming cleanup on failure.
            if constexpr (requires(T& resourceValue) { resourceValue.shutdown(); }) {
                static_assert(noexcept(this->resource->shutdown()));
                static_assert(std::is_void_v<decltype(this->resource->shutdown())>);
                this->resource->shutdown();
            }
            if constexpr (requires(T* resourcePointer) { T::close(resourcePointer); }) {
                static_assert(noexcept(T::close(this->resource.get())));
                static_assert(std::is_void_v<decltype(T::close(this->resource.get()))>);
                T::close(this->resource.release());
            }
            throw;
        }
    }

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
        state = std::move(other.state);
        return *this;
    }

    explicit operator bool() const noexcept {
        return resource != nullptr;
    }

    void reset(std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (resource == nullptr) {
            return;
        }
        if (state->closing) {
            print(std::cerr,
                std::to_array<PrintArg>({sourceLocation, ": reentrant owned resource reset\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        state->closing = true;
        if constexpr (requires(T& resourceValue) { resourceValue.shutdown(); }) {
            static_assert(noexcept(resource->shutdown()));
            static_assert(std::is_void_v<decltype(resource->shutdown())>);
            resource->shutdown();
        }
        if (!state->borrowers.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": released owned resource with outstanding borrowers:\n"}));
            for (const Borrower& borrower : state->borrowers) {
                print(std::cerr,
                    std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
            }
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        if constexpr (requires(T* resourcePointer) { T::close(resourcePointer); }) {
            static_assert(noexcept(T::close(resource.get())));
            static_assert(std::is_void_v<decltype(T::close(resource.get()))>);
            T::close(resource.release());
        } else {
            static_assert(std::is_nothrow_destructible_v<T>);
            resource.reset();
        }
        state->resource = nullptr;
        state.reset();
    }

    // Empty/moved-from owners yield an empty weak reference. Owner moves preserve
    // existing weak references; reset and replacement never retarget old ones.
    [[nodiscard]] Weak<T> weak() const noexcept;

    [[nodiscard]] T* operator->() const noexcept {
        return get();
    }

    [[nodiscard]] T& operator*() const noexcept {
        return *get();
    }

    [[nodiscard]] T*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": owned handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource.get();
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (resource == nullptr || state->closing) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": owned handle is empty, closing, or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrowed<T>(sourceLocation, state->borrowers, resource.get());
    }

    // The native API must guarantee that its binding is still alive. This
    // cannot validate an arbitrary dangling void*. Resource types do not borrow.
    [[nodiscard]] static Borrowed<T> borrow(void* nativeData,
        std::source_location sourceLocation = std::source_location::current()) noexcept {
        if (nativeData == nullptr) {
            print(std::cerr,
                std::to_array<PrintArg>({sourceLocation, ": missing native ownership binding\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        State* state = static_cast<Any*>(nativeData)->cast<State*>();
        if (state == nullptr || state->resource == nullptr || state->closing) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": invalid or closing native ownership binding\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrowed<T>(sourceLocation, state->borrowers, state->resource);
    }

    // For native callback recovery only, never an independently retained lifetime claim.
    [[nodiscard]] State* getBinding() const noexcept {
        return state.get();
    }

private:
    std::unique_ptr<T> resource = nullptr;
    std::shared_ptr<State> state = nullptr;
};

// Copyable, non-owning lifetime observation. No direct pointer access: lock()
// must first register a Borrowed<T>. Locking allocates nothing and fails once
// owner reset begins, even if native destruction is deferred. Shared metadata
// does not make resources or the intrusive borrower list thread-safe: lock(),
// owner reset, and borrower registration changes must all be serialized.
template <typename T> class Weak {
public:
    Weak() noexcept = default;

    explicit Weak(std::weak_ptr<typename Owned<T>::State> state) noexcept
        : state(std::move(state)) {}

    [[nodiscard]] std::optional<Borrowed<T>> lock(std::source_location sourceLocation) const noexcept {
        const std::shared_ptr<typename Owned<T>::State> lockedState = state.lock();
        if (lockedState == nullptr || lockedState->closing || lockedState->resource == nullptr) {
            return std::nullopt;
        }
        return Borrowed<T>(sourceLocation, lockedState->borrowers, lockedState->resource);
    }

    // Supply source_location::current() explicitly to record the caller's borrow
    // creation site; the no-argument form records this lock implementation site.
    [[nodiscard]] std::optional<Borrowed<T>> lock() const noexcept {
        return lock(std::source_location::current());
    }

    void reset() noexcept {
        state.reset();
    }

private:
    std::weak_ptr<typename Owned<T>::State> state = {};
};

template <typename T> Weak<T> Owned<T>::weak() const noexcept {
    return Weak<T>(state);
}

} // namespace amj::safe
