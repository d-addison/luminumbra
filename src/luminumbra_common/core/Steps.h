#pragma once

#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <utility>

namespace Luminumbra::Core {

// Owner-thread work written as one function that can be left at each `co_yield` and resumed
// later, on the same thread. The same body serves both kinds of caller: `run` goes to the end and
// waits for jobs on the way, `pump` does a bounded part and never waits.
//
//     Steps Prepare() {
//         co_yield Steps::Pause{};                       // more to do, a good place to stop
//         co_yield Steps::Jobs{[..] { return idle; },    // cannot go on before these jobs end
//                              [..] { wait_for_them(); }};
//         co_return co_await Other();                    // a part that is a function of its own
//     }
//
// Parameters taken by reference must outlive the steps. Dropping unfinished steps destroys the
// locals of the body, so jobs that use them need a guard that waits.
class [[nodiscard]] Steps {
public:
    struct Pause {};
    struct Jobs {
        std::function<bool()> done;
        std::function<void()> wait;
    };

    struct promise_type;
    using Handle = std::coroutine_handle<promise_type>;

private:
    // Kept by the outermost body: where it stopped, and what for.
    struct Position {
        Handle innermost;
        const Jobs* jobs = nullptr;
    };

public:
    struct promise_type {
        Position own;
        Position* position = &own;
        Handle caller;
        bool result = false;
        std::exception_ptr error;

        Steps get_return_object() {
            own.innermost = Handle::from_promise(*this);
            return Steps(own.innermost);
        }
        std::suspend_always initial_suspend() noexcept {
            return {};
        }
        auto final_suspend() noexcept {
            struct Return {
                bool await_ready() noexcept {
                    return false;
                }
                std::coroutine_handle<> await_suspend(Handle self) noexcept {
                    auto& promise = self.promise();
                    if (!promise.caller)
                        return std::noop_coroutine();
                    promise.position->innermost = promise.caller;
                    return promise.caller;
                }
                void await_resume() noexcept {}
            };
            return Return{};
        }
        void return_value(bool value) {
            result = value;
        }
        void unhandled_exception() {
            error = std::current_exception();
        }
        std::suspend_always yield_value(Pause) {
            return {};
        }
        auto yield_value(Jobs jobs) {
            struct Wait {
                Position& position;
                Jobs jobs;
                bool await_ready() {
                    return jobs.done();
                }
                void await_suspend(Handle) {
                    position.jobs = &jobs;
                }
                void await_resume() {
                    position.jobs = nullptr;
                }
            };
            return Wait{*position, std::move(jobs)};
        }
    };

    Steps(Steps&& other) noexcept
        : m_body(std::exchange(other.m_body, {})) {}
    Steps& operator=(Steps&& other) noexcept {
        if (this != &other) {
            if (m_body)
                m_body.destroy();
            m_body = std::exchange(other.m_body, {});
        }
        return *this;
    }
    ~Steps() {
        if (m_body)
            m_body.destroy();
    }

    bool finished() const {
        return m_body.done();
    }
    // Stopped at jobs that are still running; a pump would do nothing.
    bool waiting() const {
        const auto* jobs = m_body.promise().own.jobs;
        return !finished() && jobs && !jobs->done();
    }
    // What the body returned, or its exception. Only when finished.
    bool result() const {
        if (const auto& error = m_body.promise().error)
            std::rethrow_exception(error);
        return m_body.promise().result;
    }

    // Goes on until `enough` says so, jobs are still running, or the end is reached. Does at least
    // one part when it can. Returns how many parts it did.
    template<typename Enough>
    std::size_t pump(Enough&& enough) {
        std::size_t parts = 0;
        while (!finished() && !waiting() && (parts == 0 || !enough())) {
            m_body.promise().own.innermost.resume();
            ++parts;
        }
        return parts;
    }

    bool run() {
        while (!finished()) {
            if (const auto* jobs = m_body.promise().own.jobs)
                jobs->wait();
            m_body.promise().own.innermost.resume();
        }
        return result();
    }

    // Awaiting steps runs them as a part of the awaiting body.
    auto operator co_await() && {
        struct Call {
            Handle body;
            bool await_ready() {
                return false;
            }
            std::coroutine_handle<> await_suspend(Handle caller) {
                body.promise().caller = caller;
                body.promise().position = caller.promise().position;
                body.promise().position->innermost = body;
                return body;
            }
            bool await_resume() {
                if (body.promise().error)
                    std::rethrow_exception(body.promise().error);
                return body.promise().result;
            }
        };
        return Call{m_body};
    }

private:
    explicit Steps(Handle body)
        : m_body(body) {}

    Handle m_body;
};

} // namespace Luminumbra::Core
