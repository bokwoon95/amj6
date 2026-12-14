#include "safe.hpp"

#include <cpptrace/basic.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <iostream>
#include <ostream>
#include <source_location>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace amj::safe {

void PrintArg::print(std::ostream& out) const {
    static_assert(std::variant_size_v<decltype(value)> == 7);
    switch (value.index()) {
        case 0: {
            const std::string_view* text = std::get_if<0>(&value);
            if (text != nullptr) {
                out << *text;
                return;
            }
            break;
        }
        case 1: {
            const bool* boolean = std::get_if<1>(&value);
            if (boolean != nullptr) {
                out << *boolean;
                return;
            }
            break;
        }
        case 2: {
            const std::int64_t* number = std::get_if<2>(&value);
            if (number != nullptr) {
                out << *number;
                return;
            }
            break;
        }
        case 3: {
            const std::uint64_t* number = std::get_if<3>(&value);
            if (number != nullptr) {
                out << *number;
                return;
            }
            break;
        }
        case 4: {
            const long double* number = std::get_if<4>(&value);
            if (number != nullptr) {
                out << *number;
                return;
            }
            break;
        }
        case 5: {
            const std::source_location* sourceLocation = std::get_if<5>(&value);
            if (sourceLocation != nullptr) {
                out << sourceLocation->file_name() << ':' << sourceLocation->line() << ':'
                    << sourceLocation->column() << ':' << sourceLocation->function_name();
                return;
            }
            break;
        }
        case 6: {
            const std::error_code* errorCode = std::get_if<6>(&value);
            if (errorCode != nullptr) {
                out << errorCode->message();
                return;
            }
            break;
        }
        default: {
            break;
        }
    }
    out << "<invalid PrintArg>";
}

void print(std::ostream& out, std::span<const PrintArg> printArgs) noexcept {
    try {
        bool wasString = true;
        for (const PrintArg& printArg : printArgs) {
            const bool isString = std::holds_alternative<std::string_view>(printArg.value);
            if (!wasString && !isString) {
                out << ' ';
            }
            printArg.print(out);
            wasString = isString;
        }
        out << std::flush;
    } catch (const std::exception& exception) {
        std::fputs(exception.what(), stderr);
        std::fputc('\n', stderr);
    } catch (...) {
        std::fputs("exception thrown\n", stderr);
    }
}

void printStackTrace(std::ostream& out, size_t skip, size_t maxDepth) noexcept {
    try {
        cpptrace::generate_trace(skip, maxDepth).print(out);
    } catch (const std::exception& exception) {
        std::fputs(exception.what(), stderr);
        std::fputc('\n', stderr);
    } catch (...) {
        std::fputs("exception thrown\n", stderr);
    }
}

Borrower::Borrower() noexcept : previous(this), next(this) {}

Borrower::Borrower(std::source_location sourceLocation, Borrower& previous) noexcept
    : sourceLocation(sourceLocation), previous(&previous), next(previous.next) {
    this->previous->next = this;
    next->previous = this;
}

Borrower::~Borrower() noexcept {
    previous->next = next;
    next->previous = previous;
}

Borrower::Borrower(Borrower&& other) noexcept : Borrower() {
    *this = std::move(other);
}

Borrower& Borrower::operator=(Borrower&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Unlink first: the two nodes may be neighbors in the same list.
    reset();
    sourceLocation = other.sourceLocation;
    if (other.next != &other) {
        previous = std::exchange(other.previous, &other);
        next = std::exchange(other.next, &other);
        previous->next = this;
        next->previous = this;
    }
    return *this;
}

void Borrower::reset() noexcept {
    previous->next = next;
    next->previous = previous;
    previous = this;
    next = this;
}

void Borrower::checkEmpty(std::source_location sourceLocation) const noexcept {
    if (next == this) {
        return;
    }
    print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                         ": released owned resource with outstanding borrowers:\n"}));
    for (const Borrower* borrower = next; borrower != this; borrower = borrower->next) {
        print(std::cerr, std::to_array<PrintArg>({"- ", borrower->sourceLocation, "\n"}));
    }
    printStackTrace(std::cerr, 1, 30);
    std::terminate();
}

} // namespace amj::safe
