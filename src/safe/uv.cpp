#include "uv.hpp"

#include "safe.hpp"

#include <uv.h>

#include <array>
#include <exception>
#include <expected>
#include <iostream>
#include <memory>
#include <new>
#include <source_location>
#include <string>
#include <system_error>
#include <utility>

namespace amj::safe {

namespace {
class UvErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override {
        return "uv";
    }
    std::string message(int status) const override {
        return uv_strerror(status);
    }
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
const UvErrorCategory uvErrorCategoryInstance;
} // namespace

const std::error_category& uvErrorCategory() noexcept {
    return uvErrorCategoryInstance;
}

std::expected<UvLoop, std::error_code> UvLoop::create() noexcept {
    try {
        std::unique_ptr<State> state = std::make_unique<State>();
        const int status = uv_loop_init(&state->uvLoop);
        if (status != 0) {
            return std::unexpected(std::error_code(status, uvErrorCategory()));
        }
        UvLoop uvLoop;
        uvLoop.state = std::move(state);
        return uvLoop;
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
}

UvLoop::~UvLoop() noexcept {
    const std::error_code errorCode = close();
    if (errorCode) {
        print(std::cerr, std::to_array<PrintArg>({std::source_location::current(),
                             ": UvLoop.close: ", errorCode, "\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
}

std::error_code UvLoop::close(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        return {};
    }
    if (!state->borrowers.empty()) {
        print(std::cerr, std::to_array<PrintArg>({sourceLocation,
                             ": closed UvLoop with outstanding borrowers:\n"}));
        for (const Borrower& borrower : state->borrowers) {
            print(std::cerr, std::to_array<PrintArg>({"- ", borrower.getSourceLocation(), "\n"}));
        }
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    const int status = uv_loop_close(&state->uvLoop);
    if (status != 0) {
        return std::error_code(status, uvErrorCategory());
    }
    state.reset();
    return {};
}

uv_loop_t* UvLoop::get(std::source_location sourceLocation) const noexcept {
    if (state == nullptr) {
        print(std::cerr,
            std::to_array<PrintArg>({sourceLocation, ": UvLoop is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return &state->uvLoop;
}

Borrowed<UvLoop> UvLoop::borrow(std::source_location sourceLocation) noexcept {
    if (state == nullptr) {
        print(std::cerr,
            std::to_array<PrintArg>({sourceLocation, ": UvLoop is empty or moved-from\n"}));
        printStackTrace(std::cerr, 1, 30);
        std::terminate();
    }
    return Borrowed<UvLoop>(sourceLocation, state->borrowers, &state->uvLoop);
}

} // namespace amj::safe
