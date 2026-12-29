/// @file test_cqrs_app.hpp
/// @brief Declaration of `TestCqrsApplication`, the sample CQRS app backing the C++ test host.
/// @details Provides command/query handlers, event publishing, single-active-transaction rollback/commit snapshots,
/// undo history management, shared-memory field operations, and optional dispatcher thread-affinity enforcement.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/host.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "contracts.hpp"

/// @brief Sample CQRS application and contract types used by the C++ integration test host.
namespace vivarium_test_host
{

    /// @brief Stateful in-memory CQRS application exercising commands, queries, events, transactions, and shared
    /// memory.
    /// @details Designed to execute on a single dispatcher thread when `expected_thread_id` is supplied; mutations
    /// record pre-state snapshots on an undo stack unless executed inside an active transaction scope.
    class TestCqrsApplication
    {
    public:
        /// @brief Constructs a new `TestCqrsApplication` instance.
        /// @param[in] expected_thread_id Optional thread ID that all handler calls must run on; disables checks when
        /// unset.
        explicit TestCqrsApplication(std::optional<std::thread::id> expected_thread_id = std::nullopt);

        /// @brief Attaches the owning `VivariumHost` used for event publishing and shared-memory leases.
        /// @param[in] host Non-owning pointer to the host, or `nullptr` to detach.
        void set_host(vivarium::VivariumHost* host) noexcept { host_ = host; }

        /// @brief Builds the `vivarium::Contract` binding all sample commands, queries, and events to this instance.
        /// @return Compiled `sample_app` contract ready to pass to `VivariumHost`.
        [[nodiscard]] vivarium::Contract build_contract();

        /// @brief Creates a new scene object, records an undo snapshot, and publishes `scene.object_created`.
        /// @param[in] cmd Creation parameters including name, kind, initial position, and optional tag.
        /// @param[in] ct Cancellation token observed before mutating state.
        /// @return Snapshot DTO of the newly created object.
        /// @throws vivarium::ValidationException If `cmd.name` is empty or whitespace-only.
        SceneObjectDto execute_command(const CreateObjectCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Translates an existing scene object by `(dx, dy, dz)` and records an undo snapshot.
        /// @param[in] cmd Target object identifier and relative displacement vector.
        /// @param[in] ct Cancellation token observed before mutating state.
        /// @throws vivarium::ValidationException If the object does not exist or any displacement component is NaN.
        void execute_command(const MoveObjectCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Renames an existing scene object and records an undo snapshot.
        /// @param[in] cmd Target object identifier and replacement name.
        /// @param[in] ct Cancellation token observed before mutating state.
        /// @throws vivarium::ValidationException If `cmd.new_name` is empty/whitespace or the object does not exist.
        void execute_command(const RenameObjectCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Reverts state to the most recent undo snapshot on the stack.
        /// @param[in] cmd Empty undo command payload.
        /// @param[in] ct Cancellation token observed before mutating state.
        /// @return `true` if a snapshot was popped and restored; `false` if the undo stack was empty.
        /// @throws vivarium::ValidationException If called while a transaction scope is active.
        bool execute_command(const UndoCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Allocates a 2D `f64` shared-memory tensor initialized to `cmd.initial_value`.
        /// @param[in] cmd Requested row count, column count, and initial scalar value.
        /// @param[in] ct Cancellation token observed before allocating.
        /// @return Serialized `TensorRef` descriptor for the new shared-memory lease.
        /// @throws vivarium::ValidationException If `cmd.rows` or `cmd.cols` is not positive.
        /// @throws std::runtime_error If no `VivariumHost` is attached.
        vivarium::TensorRef execute_command(const AllocateFieldCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Scales all `f64` elements in an active shared-memory lease by `cmd.factor`.
        /// @param[in] cmd Lease identifier and multiplicative scale factor.
        /// @param[in] ct Cancellation token observed before mutating the lease.
        /// @throws vivarium::SharedMemoryException If the requested lease is not active.
        void execute_command(const ApplyFieldScaleCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Allocates a 1D `u8` shared-memory byte buffer filled with `cmd.fill_value`.
        /// @param[in] cmd Requested byte length and fill byte value.
        /// @param[in] ct Cancellation token observed before allocating.
        /// @return Serialized `TensorRef` descriptor for the new raw byte lease.
        /// @throws vivarium::ValidationException If `cmd.byte_length` is negative.
        /// @throws std::runtime_error If no `VivariumHost` is attached.
        vivarium::TensorRef execute_command(const AllocateRawBytesCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Blocks for `cmd.duration_ms` milliseconds unless cancelled early.
        /// @param[in] cmd Delay duration in milliseconds.
        /// @param[in] ct Cancellation token waited on for cooperative cancellation.
        /// @return The completed duration in milliseconds.
        /// @throws vivarium::ValidationException If `cmd.duration_ms` is negative.
        /// @throws vivarium::OperationCancelledException If `ct` is cancelled before the delay elapses.
        std::int32_t execute_command(const SimulateSlowCommand& cmd, const vivarium::CancellationToken& ct);

        /// @brief Returns all scene objects or only those matching `q.filter_kind`.
        /// @param[in] q Query filter options.
        /// @param[in] ct Cancellation token observed before reading state.
        /// @return Vector of matching `SceneObjectDto` entries.
        std::vector<SceneObjectDto> execute_query(const GetObjectsQuery& q, const vivarium::CancellationToken& ct);

        /// @brief Returns the ordered list of labels currently stored on the undo stack.
        /// @param[in] q Empty history query payload.
        /// @param[in] ct Cancellation token observed before reading state.
        /// @return Undo entry labels from oldest to most recent.
        std::vector<std::string> execute_query(const GetHistoryQuery& q, const vivarium::CancellationToken& ct);

        /// @brief Computes summary statistics over an active `f64` shared-memory field lease.
        /// @param[in] q Query containing the target lease identifier.
        /// @param[in] ct Cancellation token observed before inspecting the lease.
        /// @return Element count, minimum, maximum, sum, and mean.
        /// @throws vivarium::SharedMemoryException If the requested lease is not active.
        FieldStatsDto execute_query(const ComputeFieldStatsQuery& q, const vivarium::CancellationToken& ct);

        /// @brief Computes the unsigned byte sum checksum of an active `u8` shared-memory lease.
        /// @param[in] q Query containing the target lease identifier.
        /// @param[in] ct Cancellation token observed before inspecting the lease.
        /// @return Sum of all bytes interpreted as unsigned 8-bit integers.
        /// @throws vivarium::SharedMemoryException If the requested lease is not active.
        std::int64_t execute_query(const ChecksumRawBytesQuery& q, const vivarium::CancellationToken& ct);

        /// @brief Opens a single-level transaction scope capturing the pre-transaction scene snapshot.
        /// @param[in] label Label stored on the undo stack if the transaction commits.
        /// @param[in] ct Cancellation token passed by the dispatcher (unused here).
        /// @return RAII scope that rolls back state on destruction unless `commit()` is called.
        /// @throws vivarium::TransactionAbortedException If another transaction is already active.
        std::unique_ptr<vivarium::ITransactionScope> begin_transaction(
            std::string_view label, const vivarium::CancellationToken& ct
        );

    private:
        /// @brief Captured pre-mutation state pushed onto `undo_stack_`.
        struct UndoEntry
        {
            /// @brief Human-readable operation or transaction label.
            std::string label;
            /// @brief Deep copy of `objects_` taken before the mutation.
            std::vector<SceneObjectDto> snapshot;
            /// @brief Value of `next_object_id_` before the mutation.
            std::int32_t next_id = 1;
        };

        /// @brief RAII transaction scope that restores pre-transaction state if dropped uncommitted.
        class ActiveTxState final : public vivarium::ITransactionScope
        {
        public:
            /// @brief Captures the pre-transaction snapshot for rollback or commit.
            /// @param[in,out] app Owning application whose state is guarded by this scope.
            /// @param[in] label Label recorded in the undo stack upon commit.
            /// @param[in] pre_snapshot Copy of `objects_` captured when the transaction began.
            /// @param[in] pre_next_id Value of `next_object_id_` captured when the transaction began.
            ActiveTxState(
                TestCqrsApplication& app,
                std::string label,
                std::vector<SceneObjectDto> pre_snapshot,
                std::int32_t pre_next_id
            );

            /// @brief Rolls back `app_` to the captured snapshot when uncommitted and clears `tx_active_`.
            ~ActiveTxState() override;

            /// @brief Marks the transaction committed and pushes the pre-transaction snapshot onto the undo stack.
            /// @param[in] ct Cancellation token passed by the dispatcher (unused here).
            void commit(const vivarium::CancellationToken& ct) override;

        private:
            /// @brief Reference to the owning `TestCqrsApplication`.
            TestCqrsApplication& app_;
            /// @brief Label for the undo entry created on commit.
            std::string label_;
            /// @brief Snapshot of `objects_` from before the transaction started.
            std::vector<SceneObjectDto> pre_snapshot_;
            /// @brief Value of `next_object_id_` from before the transaction started.
            std::int32_t pre_next_id_;
            /// @brief Tracks whether `commit()` completed so the destructor skips rollback.
            bool committed_ = false;
        };

        /// @brief Throws `std::runtime_error` if called from a thread other than `expected_thread_id_`.
        void verify_thread_affinity() const;

        /// @brief Appends an undo snapshot for a standalone command when no transaction is active.
        /// @param[in] label Human-readable label describing the pending mutation.
        void record_implicit_undo(std::string_view label);

        /// @brief Resolves an active shared-memory lease from the attached host.
        /// @param[in] lease_id Lease identifier supplied by the caller.
        /// @return Shared pointer to the active lease.
        /// @throws std::runtime_error If no `VivariumHost` is attached.
        /// @throws vivarium::SharedMemoryException If the lease does not exist or is no longer active.
        std::shared_ptr<vivarium::MemoryLease> require_lease(std::string_view lease_id) const;

        /// @brief Optional dispatcher thread ID enforced on every handler and transaction call.
        std::optional<std::thread::id> expected_thread_id_;
        /// @brief Non-owning pointer to the host used for event publishing and shared memory.
        vivarium::VivariumHost* host_ = nullptr;
        /// @brief Current list of live scene objects.
        std::vector<SceneObjectDto> objects_;
        /// @brief LIFO stack of undo snapshots captured before commands or committed transactions.
        std::vector<UndoEntry> undo_stack_;
        /// @brief Next monotonic identifier assigned to newly created objects.
        std::int32_t next_object_id_ = 1;
        /// @brief Indicates whether an `ActiveTxState` scope is currently open.
        bool tx_active_ = false;
    };

}  // namespace vivarium_test_host
