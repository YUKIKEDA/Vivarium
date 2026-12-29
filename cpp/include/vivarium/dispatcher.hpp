#pragma once

#include "vivarium/errors.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace vivarium
{

    class CancellationSource;

    /// Lightweight cooperative cancellation token passed to handlers and transaction scopes.
    class CancellationToken
    {
    public:
        struct State
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::atomic<bool> cancelled{false};
            std::vector<std::function<void()>> callbacks;
        };

        CancellationToken() = default;

        [[nodiscard]] static CancellationToken none() noexcept { return CancellationToken{}; }

        [[nodiscard]] bool is_cancelled() const noexcept
        {
            return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
        }

        void throw_if_cancelled() const
        {
            if (is_cancelled())
            {
                throw OperationCancelledException();
            }
        }

        /// Waits up to duration unless cancelled.
        /// Returns true if the full duration elapsed without cancellation; false if cancelled.
        template <typename Rep, typename Period> bool wait_for(std::chrono::duration<Rep, Period> duration) const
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

        /// Registers a callback invoked immediately if already cancelled, or upon cancellation.
        void register_callback(std::function<void()> cb) const
        {
            if (state_ == nullptr)
            {
                return;
            }
            bool fire_now = false;
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                if (state_->cancelled.load(std::memory_order_acquire))
                {
                    fire_now = true;
                }
                else
                {
                    state_->callbacks.push_back(std::move(cb));
                    return;
                }
            }
            if (fire_now && cb)
            {
                cb();
            }
        }

    private:
        friend class CancellationSource;

        explicit CancellationToken(std::shared_ptr<State> state) : state_(std::move(state)) {}

        std::shared_ptr<State> state_;
    };

    /// Owns and triggers a CancellationToken.
    class CancellationSource
    {
    public:
        CancellationSource() : state_(std::make_shared<CancellationToken::State>()) {}

        /// Creates a CancellationSource that is automatically cancelled when parent is cancelled.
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
                parent.register_callback([weak]
                {
                    if (auto locked = weak.lock())
                    {
                        locked->cancel();
                    }
                });
            }
            return src;
        }

        [[nodiscard]] CancellationToken token() const noexcept { return CancellationToken(state_); }

        [[nodiscard]] bool is_cancelled() const noexcept { return state_->cancelled.load(std::memory_order_acquire); }

        void cancel() const
        {
            std::vector<std::function<void()>> to_run;
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                if (state_->cancelled.exchange(true, std::memory_order_acq_rel))
                {
                    return;
                }
                to_run.swap(state_->callbacks);
            }
            state_->cv.notify_all();
            for (auto& cb : to_run)
            {
                if (cb)
                {
                    cb();
                }
            }
        }

    private:
        std::shared_ptr<CancellationToken::State> state_;
    };

    /// Active host-side transaction scope (Undo/Redo group and UI redraw suspension).
    /// Destructor must roll back pending changes if commit() was not called.
    class ITransactionScope
    {
    public:
        virtual ~ITransactionScope() = default;
        virtual void commit(const CancellationToken& ct) = 0;
    };

    /// Default no-op transaction scope for hosts without Undo/Redo state.
    class NoOpTransactionScope final : public ITransactionScope
    {
    public:
        void commit(const CancellationToken&) override {}
    };

    /// Abstraction for marshaling CQRS execution and transaction lifecycle onto a UI/main thread.
    class IDispatcherScheduler
    {
    public:
        virtual ~IDispatcherScheduler() = default;
        virtual void post(std::function<void()> work) = 0;

        /// Runs fn synchronously on the target scheduler thread and propagates return value or exception.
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

    /// Dedicated single-thread dispatcher scheduler simulating a desktop GUI main thread.
    class SingleThreadDispatcherScheduler final : public IDispatcherScheduler
    {
    public:
        SingleThreadDispatcherScheduler() : thread_([this] { pump_loop(); })
        {
            // Wait until worker thread ID is captured.
            std::unique_lock<std::mutex> lock(mutex_);
            ready_cv_.wait(lock, [this] { return started_; });
        }

        ~SingleThreadDispatcherScheduler() override { stop(); }

        SingleThreadDispatcherScheduler(const SingleThreadDispatcherScheduler&) = delete;
        SingleThreadDispatcherScheduler& operator=(const SingleThreadDispatcherScheduler&) = delete;

        [[nodiscard]] std::thread::id thread_id() const noexcept { return thread_id_; }

        void post(std::function<void()> work) override
        {
            if (std::this_thread::get_id() == thread_id_)
            {
                work();
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_)
                {
                    throw std::runtime_error("SingleThreadDispatcherScheduler is stopped.");
                }
                queue_.push_back(std::move(work));
            }
            cv_.notify_one();
        }

        void stop()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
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
        void pump_loop()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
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

        std::mutex mutex_;
        std::condition_variable cv_;
        std::condition_variable ready_cv_;
        std::deque<std::function<void()>> queue_;
        std::thread::id thread_id_;
        bool started_ = false;
        bool stopping_ = false;
        std::thread thread_;
    };

}  // namespace vivarium
