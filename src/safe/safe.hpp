#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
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

template <typename T> class Owned;
template <typename T> class Borrowed;
template <typename T> class Weak;

template <typename T> class Owned {
public:
    Owned() noexcept = default;

    explicit Owned(std::unique_ptr<T> resource) : resource(std::move(resource)) {
        if (this->resource == nullptr) {
            return;
        }
        try {
            state = std::make_shared<State>();
        } catch (...) {
            if constexpr (requires(T* resource) { T::destroy(resource); }) {
                static_assert(noexcept(T::destroy(this->resource.get())));
                static_assert(std::is_void_v<decltype(T::destroy(this->resource.get()))>);
                T::destroy(this->resource.release());
            }
            throw;
        }
        state->resource = this->resource.get();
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

    [[nodiscard]] T& operator*() const noexcept {
        if (resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({"owned handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return *resource.get();
    }

    [[nodiscard]] T* operator->() const noexcept {
        if (resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({"owned handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource.get();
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
        if constexpr (requires(T* resource) { T::destroy(resource); }) {
            static_assert(noexcept(T::destroy(resource.get())));
            static_assert(std::is_void_v<decltype(T::destroy(resource.get()))>);
            T::destroy(resource.release());
        } else {
            static_assert(std::is_nothrow_destructible_v<T>);
            resource.reset();
        }
        state.reset();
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
        return Borrowed<T>(sourceLocation, state->borrowers, state.get());
    }

    [[nodiscard]] Weak<T>
    weak(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (resource == nullptr || state->closing) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": owned handle is empty, closing, or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Weak<T>(std::weak_ptr<State>(state));
    };

private:
    struct State : std::enable_shared_from_this<State> {
        T* resource = nullptr;
        mutable Borrower borrowers = {};
        bool closing = false;
    };
    friend class Borrowed<T>; // Borrowed<T> needs access to Owned<T>::State.
    friend class Weak<T>;     // Weak<T> needs access to Owned<T>::State.
    std::unique_ptr<T> resource = nullptr;
    std::shared_ptr<State> state = nullptr;
};

template <typename T> class Borrowed {
public:
    Borrowed() = default;

    Borrowed(std::source_location sourceLocation, Borrower& previous,
        typename Owned<T>::State* state) noexcept
        : borrower(sourceLocation, previous), state(state) {}

    ~Borrowed() = default;

    Borrowed(const Borrowed&) = delete;

    Borrowed& operator=(const Borrowed&) = delete;

    Borrowed(Borrowed&& other) noexcept
        : borrower(std::move(other.borrower)), state(std::exchange(other.state, nullptr)) {}

    Borrowed& operator=(Borrowed&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        borrower = std::move(other.borrower);
        state = std::exchange(other.state, nullptr);
        return *this;
    }

    explicit operator bool() const noexcept {
        return !borrower.empty();
    }

    [[nodiscard]] T& operator*() const noexcept {
        if (borrower.empty() || state == nullptr || state->resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({"borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return *state->resource;
    }

    [[nodiscard]] T* operator->() const noexcept {
        if (borrower.empty() || state == nullptr || state->resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({"borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return state->resource;
    }

    void reset() noexcept {
        borrower.reset();
        state = nullptr;
    }

    [[nodiscard]] T*
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty() || state == nullptr || state->resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return state->resource;
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty() || state == nullptr || state->resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrowed<T>(sourceLocation, borrower, state);
    }

    [[nodiscard]] Weak<T>
    weak(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty() || state == nullptr || state->resource == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Weak<T>(state->weak_from_this());
    };

private:
    mutable Borrower borrower = {};
    Owned<T>::State* state = nullptr;
};

template <typename T> class Weak {
public:
    Weak() noexcept = default;

    explicit Weak(std::weak_ptr<typename Owned<T>::State> state) noexcept
        : state(std::move(state)) {}

    [[nodiscard]] std::optional<Borrowed<T>>
    lock(std::source_location sourceLocation) const noexcept {
        const std::shared_ptr<typename Owned<T>::State> lockedState = state.lock();
        if (lockedState == nullptr || lockedState->closing || lockedState->resource == nullptr) {
            return std::nullopt;
        }
        return Borrowed<T>(sourceLocation, lockedState->borrowers, lockedState.get());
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
