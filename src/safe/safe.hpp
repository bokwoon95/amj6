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
#include <typeinfo>
#include <utility>
#include <variant>

namespace amj::safe {

// Text is borrowed and must remain valid until printing finishes.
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

template <typename T> class Borrowed {
public:
    Borrowed() = default;

    Borrowed(std::source_location sourceLocation, Borrower& previous,
        decltype(std::declval<const T&>().get()) resource) noexcept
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
    }

    [[nodiscard]] decltype(std::declval<const T&>().get())
    get(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return resource;
    }

    [[nodiscard]] Borrowed<T>
    borrow(std::source_location sourceLocation = std::source_location::current()) const noexcept {
        if (borrower.empty()) {
            print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                                 ": borrowed handle is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return Borrowed<T>(sourceLocation, borrower, resource);
    }

private:
    mutable Borrower borrower = {};
    decltype(std::declval<const T&>().get()) resource = {};
};

class BorrowedAny {
public:
    BorrowedAny() noexcept = default;

    template <typename T>
    BorrowedAny(Borrowed<T> borrowed)
        : state(std::make_unique<TypedState<T>>(std::move(borrowed))) {}

    ~BorrowedAny() = default;
    BorrowedAny(const BorrowedAny&) = delete;
    BorrowedAny& operator=(const BorrowedAny&) = delete;
    BorrowedAny(BorrowedAny&&) noexcept = default;
    BorrowedAny& operator=(BorrowedAny&&) noexcept = default;

    explicit operator bool() const noexcept {
        return state != nullptr && state->hasValue();
    }

    template <typename T>
    [[nodiscard]] decltype(std::declval<const T&>().get()) get() const noexcept {
        if (state == nullptr) {
            print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                                 ": BorrowedAny.get: wrapper is empty or moved-from\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        const TypedState<T>* typedState = dynamic_cast<const TypedState<T>*>(state.get());
        if (typedState == nullptr) {
            const State* s = state.get();
            print(std::cerr,
                std::to_array<PrintArg>({std::source_location::current(), ": BorrowedAny.get: got ",
                    typeid(*s).name(), ", want ", typeid(TypedState<T>).name(), "\n"}));
            printStackTrace(std::cerr, 1, 30);
            std::terminate();
        }
        return typedState->borrowed.get();
    }

    void reset() noexcept {
        state.reset();
    }

private:
    struct State {
        virtual ~State() = default;
        virtual bool hasValue() const noexcept = 0;
    };

    template <typename T> struct TypedState : State {
        TypedState(Borrowed<T> borrowed) noexcept : borrowed(std::move(borrowed)) {}
        bool hasValue() const noexcept override {
            return static_cast<bool>(borrowed);
        }
        Borrowed<T> borrowed = {};
    };

    std::unique_ptr<State> state = nullptr;
};

} // namespace amj::safe
