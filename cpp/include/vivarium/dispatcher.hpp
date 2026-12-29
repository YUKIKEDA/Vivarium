/// @file dispatcher.hpp
/// @brief Cooperative cancellation primitives, transaction scopes, and main-thread dispatcher schedulers.
/// @details Provides lightweight thread-safe cancellation tokens and linked sources, the host transaction
///          scope interface used to wrap CQRS command execution, and a dedicated single-thread scheduler
///          implementation suitable for GUI-style main-thread marshaling.

#pragma once

#include "vivarium/errors.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

/// @brief Root namespace for the Vivarium C++ IPC runtime and contract library.
namespace vivarium
{

    /// @brief Forward declaration of the cancellation source that owns and triggers a token.
    class CancellationSource;

    /// @brief Lightweight cooperative cancellation token passed to handlers and transaction scopes.
    /// @details Holds a shared reference to a CancellationToken::State object, or null for a
    ///          non-cancellable sentinel token returned by none().
    class CancellationToken
    {
    public:
        /// @brief Shared thread-safe state backing a CancellationToken and its owning CancellationSource.
        struct State
        {
            /// @brief Mutex protecting callbacks and condition variable synchronization.
            std::mutex mutex;
            /// @brief Condition variable signaled when cancellation is requested.
            std::condition_variable cv;
            /// @brief Atomic cancellation flag observed lock-free with acquire-release ordering.
            std::atomic<bool> cancelled{false};
            /// @brief Monotonically increasing identifier assigned to registered callbacks.
            std::uint64_t next_callback_id{1};
            /// @brief Pending callbacks to invoke exactly once when cancellation occurs.
            std::vector<std::pair<std::uint64_t, std::function<void()>>> callbacks;
            /// @brief Identifier of the callback currently executing outside `mutex`, or 0 if idle.
            std::uint64_t active_callback_id{0};
            /// @brief Thread executing the active callback so self-unregistration skips waiting.
            std::thread::id active_callback_thread{};
        };

        /// @brief Constructs an empty, non-cancellable token.
        CancellationToken() = default;

        /// @brief Returns a non-cancellable sentinel token.
        /// @return Empty CancellationToken with no backing state.
        [[nodiscard]] static CancellationToken none() noexcept { return CancellationToken{}; }

        /// @brief Checks whether cancellation has been requested.
        /// @return True if this token has backing state and is cancelled; otherwise false.
        [[nodiscard]] bool is_cancelled() const noexcept
        {
            return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
        }

        /// @brief Throws OperationCancelledException if cancellation has been requested.
        /// @throws OperationCancelledException When is_cancelled() is true.
        void throw_if_cancelled() const
        {
            if (is_cancelled())
            {
                throw OperationCancelledException();
            }
        }

        /// @brief Waits for up to the specified duration unless cancellation is requested.
        /// @tparam Rep Arithmetic representation type of the duration.
        /// @tparam Period Ratio type representing the tick period of the duration.
        /// @param[in] duration Maximum time to wait. Non-positive durations return immediately.
        /// @return True if the full duration elapsed without cancellation; false if cancelled.
        template <typename Rep, typename Period>
        [[nodiscard]] bool wait_for(std::chrono::duration<Rep, Period> duration) const
        {
            if (duration <= std::chrono::duration<Rep, Period>::zero())
            {
                return !is_cancelled();
            }
            if (state_ == nullptr)
            {
                std::this_thread::sleep_for(duration);
                return true;
            }
            std::unique_lock<std::mutex> lock(state_->mutex);
            const bool cancelled =
                state_->cv.wait_for(lock, duration, [&] { return state_->cancelled.load(std::memory_order_acquire); });
            return !cancelled;
        }

        /// @brief Registers a callback invoked immediately if already cancelled, or upon cancellation.
        /// @details Has no effect for a non-cancellable token returned by none().
        /// @param[in] cb Callback functor to invoke when cancellation triggers.
        void register_callback(std::function<void()> cb) const { (void)register_callback_token(std::move(cb)); }

        /// @brief Registers a cancellation callback and returns an identifier usable with unregister_callback().
        /// @details Returns 0 for non-cancellable tokens or when the callback fired immediately because the token
        ///          was already cancelled.
        /// @param[in] cb Callback functor to invoke when cancellation triggers.
        /// @return Non-zero registration identifier if queued, or 0 otherwise.
        [[nodiscard]] std::uint64_t register_callback_token(std::function<void()> cb) const
        {
            if (state_ == nullptr)
            {
                return 0;
            }
            bool fire_now = false;
            {
                std::scoped_lock lock(state_->mutex);
                if (state_->cancelled.load(std::memory_order_acquire))
                {
                    fire_now = true;
                }
                else
                {
                    const std::uint64_t id = state_->next_callback_id++;
                    state_->callbacks.emplace_back(id, std::move(cb));
                    return id;
                }
            }
            if (fire_now && cb)
            {
                cb();
            }
            return 0;
        }

        /// @brief Removes a previously queued cancellation callback matching @p id.
        /// @details Blocks until an in-flight invocation of @p id finishes unless called re-entrantly
        ///          from the callback thread itself.
        /// @param[in] id Registration identifier returned by register_callback_token(); 0 is ignored.
        void unregister_callback(std::uint64_t id) const noexcept
        {
            if (state_ == nullptr || id == 0)
            {
                return;
            }
            std::unique_lock<std::mutex> lock(state_->mutex);
            std::erase_if(state_->callbacks, [id](const auto& entry) { return entry.first == id; });
            if (state_->active_callback_id == id && std::this_thread::get_id() != state_->active_callback_thread)
            {
                state_->cv.wait(lock, [&] { return state_->active_callback_id != id; });
            }
        }

    private:
        friend class CancellationSource;

        /// @brief Constructs a token bound to the given shared cancellation state.
        /// @param[in] state Shared state owned by the creating CancellationSource.
        explicit CancellationToken(std::shared_ptr<State> state) : state_(std::move(state)) {}

        /// @brief Shared cancellation state, or null for non-cancellable tokens.
        std::shared_ptr<State> state_;
    };

    /// @brief Owns and triggers a CancellationToken.
    /// @details Supports one-shot idempotent cancellation and hierarchical linking to parent tokens.
    class CancellationSource
    {
    public:
        /// @brief Constructs a new uncancelled CancellationSource with fresh shared state.
        CancellationSource() : state_(std::make_shared<CancellationToken::State>()) {}

        /// @brief Detaches this source from any linked parent token before destroying it.
        ~CancellationSource() noexcept
        {
            if (parent_reg_id_ != 0)
            {
                parent_token_.unregister_callback(parent_reg_id_);
            }
        }

        /// @brief Deleted copy constructor because linked sources own a parent registration.
        CancellationSource(const CancellationSource&) = delete;
        /// @brief Deleted copy assignment operator.
        CancellationSource& operator=(const CancellationSource&) = delete;
        /// @brief Deleted move constructor.
        CancellationSource(CancellationSource&&) = delete;
        /// @brief Deleted move assignment operator.
        CancellationSource& operator=(CancellationSource&&) = delete;

        /// @brief Creates a CancellationSource that is automatically cancelled when parent is cancelled.
        /// @details Captures a weak_ptr to the child source so the parent does not extend its lifetime,
        ///          and unregisters the parent callback automatically when the child source is destroyed.
        /// @param[in] parent Upstream token whose cancellation propagates to the created source.
        /// @return Shared pointer to the newly created linked CancellationSource.
        [[nodiscard]] static std::shared_ptr<CancellationSource> create_linked(const CancellationToken& parent)
        {
            auto src = std::make_shared<CancellationSource>();
            if (parent.is_cancelled())
            {
                src->cancel();
            }
            else
            {
                std::weak_ptr<CancellationSource> weak = src;
                const std::uint64_t reg_id = parent.register_callback_token([weak]
                {
                    if (auto locked = weak.lock())
                    {
                        locked->cancel();
                    }
                });
                if (reg_id != 0)
                {
                    src->parent_token_ = parent;
                    src->parent_reg_id_ = reg_id;
                }
            }
            return src;
        }

        /// @brief Returns a lightweight CancellationToken observing this source.
        /// @return Token sharing this source's underlying state.
        [[nodiscard]] CancellationToken token() const noexcept { return CancellationToken(state_); }

        /// @brief Checks whether this source has been cancelled.
        /// @return True if cancel() has already been called; otherwise false.
        [[nodiscard]] bool is_cancelled() const noexcept { return state_->cancelled.load(std::memory_order_acquire); }

        /// @brief Requests cancellation, wakes all waiters, and invokes registered callbacks once.
        /// @details Subsequent calls after the first transition are no-ops. Callbacks run one at a time
        ///          outside the state mutex with active execution tracked so unregister_callback() waits
        ///          for any in-flight callback to finish.
        void cancel() const
        {
            {
                std::scoped_lock lock(state_->mutex);
                if (state_->cancelled.exchange(true, std::memory_order_acq_rel))
                {
                    return;
                }
            }
            state_->cv.notify_all();

            struct ActiveGuard
            {
                CancellationToken::State* st;

                ~ActiveGuard() noexcept
                {
                    {
                        std::scoped_lock lock(st->mutex);
                        st->active_callback_id = 0;
                        st->active_callback_thread = std::thread::id{};
                    }
                    st->cv.notify_all();
                }
            };

            while (true)
            {
                std::pair<std::uint64_t, std::function<void()>> entry;
                {
                    std::scoped_lock lock(state_->mutex);
                    if (state_->callbacks.empty())
                    {
                        break;
                    }
                    entry = std::move(state_->callbacks.front());
                    state_->callbacks.erase(state_->callbacks.begin());
                    state_->active_callback_id = entry.first;
                    state_->active_callback_thread = std::this_thread::get_id();
                }
                ActiveGuard guard{state_.get()};
                if (entry.second)
                {
                    try
                    {
                        entry.second();
                    }
                    catch (...)
                    {
                    }
                }
            }
        }

    private:
        /// @brief Shared cancellation state observed by issued tokens.
        std::shared_ptr<CancellationToken::State> state_;
        /// @brief Optional parent token linked by create_linked().
        CancellationToken parent_token_;
        /// @brief Registration ID held on `parent_token_`, or 0 when unlinked.
        std::uint64_t parent_reg_id_{0};
    };

    /// @brief Active host-side transaction scope (Undo/Redo group and UI redraw suspension).
    /// @details Implementations must roll back pending changes in their destructor if commit() was not called.
    class ITransactionScope
    {
    public:
        /// @brief Destroys the transaction scope, rolling back uncommitted changes.
        virtual ~ITransactionScope() = default;

        /// @brief Commits pending changes recorded within this transaction scope.
        /// @param[in] ct Cancellation token observed during commit.
        virtual void commit(const CancellationToken& ct) = 0;
    };

    /// @brief Default no-op transaction scope for hosts without Undo/Redo state.
    class NoOpTransactionScope final : public ITransactionScope
    {
    public:
        /// @brief Performs no operation because no host transaction is active.
        /// @param[in] ct Unused cancellation token.
        void commit(const CancellationToken& ct) override { (void)ct; }
    };

    /// @brief Abstraction for marshaling CQRS execution and transaction lifecycle onto a UI or main thread.
    class IDispatcherScheduler
    {
    public:
        /// @brief Virtual destructor for polymorphic scheduler ownership.
        virtual ~IDispatcherScheduler() = default;

        /// @brief Enqueues a work item to execute asynchronously on the target scheduler thread.
        /// @param[in] work Callable to execute on the scheduler thread.
        virtual void post(std::function<void()> work) = 0;

        /// @brief Runs a callable synchronously on the target scheduler thread and propagates result or exception.
        /// @details Wraps the callable in a std::promise/std::future pair and forwards it via post().
        /// @tparam Fn Zero-argument callable type.
        /// @param[in] fn Callable to execute on the scheduler thread.
        /// @return Value returned by fn (or void if fn returns void).
        /// @throws std::exception Re-throws any exception raised by fn on the scheduler thread.
        template <typename Fn> auto invoke(Fn&& fn) -> decltype(fn())
        {
            using ReturnT = decltype(fn());
            auto promise = std::make_shared<std::promise<ReturnT>>();
            auto future = promise->get_future();
            post([p = promise, f = std::forward<Fn>(fn)]() mutable
            {
                try
                {
                    if constexpr (std::is_void_v<ReturnT>)
                    {
                        f();
                        p->set_value();
                    }
                    else
                    {
                        p->set_value(f());
                    }
                }
                catch (...)
                {
                    p->set_exception(std::current_exception());
                }
            });
            return future.get();
        }
    };

    /// @brief Dedicated single-thread dispatcher scheduler simulating a desktop GUI main thread.
    /// @details Executes posted tasks sequentially in FIFO order on a background worker thread,
    ///          or inline when post() is called from that worker thread itself.
    class SingleThreadDispatcherScheduler final : public IDispatcherScheduler
    {
    public:
        /// @brief Starts the dedicated worker thread and waits until its thread ID is initialized.
        SingleThreadDispatcherScheduler() : thread_([this] { pump_loop(); })
        {
            // Wait until worker thread ID is captured.
            std::unique_lock<std::mutex> lock(mutex_);
            ready_cv_.wait(lock, [this] { return started_; });
        }

        /// @brief Stops the worker thread and joins it if called from another thread.
        ~SingleThreadDispatcherScheduler() override { stop(); }

        /// @brief Deleted copy constructor.
        SingleThreadDispatcherScheduler(const SingleThreadDispatcherScheduler&) = delete;
        /// @brief Deleted copy assignment operator.
        SingleThreadDispatcherScheduler& operator=(const SingleThreadDispatcherScheduler&) = delete;

        /// @brief Returns the identifier of the dedicated dispatcher thread.
        /// @return Thread ID of the worker loop.
        [[nodiscard]] std::thread::id thread_id() const noexcept { return thread_id_; }

        /// @brief Executes work inline if already on the dispatcher thread, or enqueues it otherwise.
        /// @param[in] work Callable to execute on the dispatcher thread.
        /// @throws std::runtime_error When the scheduler has already been stopped.
        void post(std::function<void()> work) override
        {
            if (std::this_thread::get_id() == thread_id_)
            {
                work();
                return;
            }
            {
                std::scoped_lock lock(mutex_);
                if (stopping_)
                {
                    throw std::runtime_error("SingleThreadDispatcherScheduler is stopped.");
                }
                queue_.push_back(std::move(work));
            }
            cv_.notify_one();
        }

        /// @brief Signals the worker loop to drain pending tasks and exit, then joins the thread.
        /// @details Idempotent and safe to call from the worker thread (skips self-join).
        void stop()
        {
            {
                std::scoped_lock lock(mutex_);
                if (stopping_)
                {
                    return;
                }
                stopping_ = true;
            }
            cv_.notify_all();
            if (thread_.joinable() && std::this_thread::get_id() != thread_id_)
            {
                thread_.join();
            }
        }

    private:
        /// @brief Worker thread loop that publishes thread_id_ and drains queued tasks until stopped.
        void pump_loop()
        {
            {
                std::scoped_lock lock(mutex_);
                thread_id_ = std::this_thread::get_id();
                started_ = true;
            }
            ready_cv_.notify_all();

            while (true)
            {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                    if (queue_.empty())
                    {
                        return;
                    }
                    task = std::move(queue_.front());
                    queue_.pop_front();
                }
                task();
            }
        }

        /// @brief Mutex protecting queue_, started_, stopping_, and thread_id_.
        std::mutex mutex_;
        /// @brief Condition variable waking the worker when work arrives or stop() is requested.
        std::condition_variable cv_;
        /// @brief Condition variable signaling the constructor once thread_id_ is captured.
        std::condition_variable ready_cv_;
        /// @brief FIFO queue of pending work items.
        std::deque<std::function<void()>> queue_;
        /// @brief Identifier of the dedicated worker thread.
        std::thread::id thread_id_;
        /// @brief True once the worker thread has recorded thread_id_.
        bool started_ = false;
        /// @brief True once stop() has initiated shutdown.
        bool stopping_ = false;
        /// @brief Dedicated worker thread running pump_loop().
        std::thread thread_;
    };

}  // namespace vivarium
