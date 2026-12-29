/// @file test_cqrs_app.cpp
/// @brief Implementation of `TestCqrsApplication` command, query, transaction, and shared-memory handlers.
/// @details Exercises Vivarium's typed contract builder, cooperative cancellation, snapshot-based undo/rollback,
/// event emission, and pinned shared-memory access for integration testing.

#include "test_cqrs_app.hpp"

#include "vivarium/errors.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <stdexcept>

namespace vivarium_test_host
{

    namespace
    {

        /// @brief Checks whether a string view is empty or contains only ASCII whitespace.
        /// @param[in] s Input text to inspect.
        /// @return `true` if every character in `s` satisfies `std::isspace`, or if `s` is empty.
        bool is_null_or_whitespace(std::string_view s) noexcept
        {
            return std::ranges::all_of(s, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
        }

        /// @brief Returns a copy of `s` with leading and trailing ASCII whitespace removed.
        /// @param[in] s Input text to trim.
        /// @return Owned string containing the trimmed slice of `s`.
        std::string trim_copy(std::string_view s)
        {
            std::size_t b = 0;
            while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
            {
                ++b;
            }
            std::size_t e = s.size();
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
            {
                --e;
            }
            return std::string(s.substr(b, e - b));
        }

    }  // namespace

    /// @brief Initializes the sample CQRS application with optional dispatcher thread-affinity checking.
    /// @param[in] expected_thread_id Optional thread ID required for all handler invocations.
    TestCqrsApplication::TestCqrsApplication(std::optional<std::thread::id> expected_thread_id) :
        expected_thread_id_(expected_thread_id)
    {
    }

    /// @brief Registers all `sample_app` commands, queries, and events using `TypedContractBuilder`.
    /// @return Compiled `vivarium::Contract` ready for host startup and SDK emission.
    vivarium::Contract TestCqrsApplication::build_contract()
    {
        vivarium::TypedContractBuilder<TestCqrsApplication> builder(*this, "sample_app");
        builder
            .command<CreateObjectCommand>(
                "scene.create_object", "Creates a new entity in the scene and returns its initial state.",
                "The created scene object snapshot."
            )
            .command<MoveObjectCommand>(
                "scene.move_object", "Translates an existing scene entity by a relative offset."
            )
            .command<RenameObjectCommand>("scene.rename_object", "Renames an existing scene entity.")
            .command<UndoCommand>(
                "scene.undo", "Undoes the most recently committed command or transaction batch.",
                "True when an undo entry was reverted."
            )
            .query<GetObjectsQuery>(
                "scene.get_objects", "Lists all objects currently in the scene, optionally filtered by category.",
                "Matching scene object snapshots."
            )
            .query<GetHistoryQuery>(
                "scene.get_history", "Returns the labels of committed Undo history entries in chronological order.",
                "Undo history labels in chronological order."
            )
            .command<AllocateFieldCommand>(
                "field.allocate_field",
                "Allocates a writable 2D float64 field in OS shared memory and returns its zero-copy TensorRef.",
                "Descriptor referencing the allocated shared-memory buffer."
            )
            .command<ApplyFieldScaleCommand>(
                "field.apply_scale",
                "Multiplies all elements of an active shared-memory float64 field in-place on the host."
            )
            .query<ComputeFieldStatsQuery>(
                "field.compute_stats",
                "Computes summary statistics directly over an active shared-memory float64 field without copying.",
                "Aggregate statistics over the field buffer."
            )
            .command<AllocateRawBytesCommand>(
                "field.allocate_raw_bytes",
                "Allocates a raw `u8` byte buffer in OS shared memory for boundary-size testing.",
                "Descriptor referencing the allocated raw byte buffer."
            )
            .query<ChecksumRawBytesQuery>(
                "field.checksum_raw_bytes",
                "Computes a simple byte-sum checksum over an active raw `u8` shared-memory buffer.",
                "Sum of all byte values in the buffer."
            )
            .command<SimulateSlowCommand>(
                "compute.simulate_slow",
                "Simulates a cancellable long-running solver step for testing cancellation and timeouts.",
                "Elapsed duration in milliseconds."
            )
            .event<ObjectCreatedEvent>(
                "scene.object_created", "Event payload broadcast whenever a new scene entity is created."
            );
        return builder.build();
    }

    /// @brief Creates a scene object after validating its name, records an undo entry, and notifies subscribers.
    /// @param[in] cmd Creation parameters including name, entity kind, initial position, and optional tag.
    /// @param[in] ct Cancellation token checked before mutating state.
    /// @return Newly created `SceneObjectDto`.
    SceneObjectDto TestCqrsApplication::execute_command(
        const CreateObjectCommand& cmd, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (is_null_or_whitespace(cmd.name))
        {
            vivarium::JsonObject err_data;
            err_data.set("field", "name");
            err_data.set("reason", "empty");
            throw vivarium::ValidationException(
                "Object name must not be empty.", vivarium::JsonValue(std::move(err_data))
            );
        }

        const std::string trimmed = trim_copy(cmd.name);
        // Capture pre-mutation snapshot before incrementing next_object_id_ so undo restores ID allocation too.
        record_implicit_undo("Create " + trimmed);
        SceneObjectDto obj{
            next_object_id_++, trimmed, cmd.kind, Vec3{cmd.x, cmd.y, cmd.z},
               cmd.tag
        };
        objects_.push_back(obj);

        if (host_ != nullptr)
        {
            host_->publish_event("scene.object_created", ObjectCreatedEvent{obj.object_id, obj.name, obj.kind});
        }
        return obj;
    }

    /// @brief Moves an existing scene object by the requested displacement after rejecting missing IDs and NaNs.
    /// @param[in] cmd Target object ID and relative `(dx, dy, dz)` offset.
    /// @param[in] ct Cancellation token checked before mutating state.
    void TestCqrsApplication::execute_command(const MoveObjectCommand& cmd, const vivarium::CancellationToken& ct)
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();

        auto it = std::ranges::find_if(objects_, [&](const SceneObjectDto& o) { return o.object_id == cmd.object_id; });
        if (it == objects_.end())
        {
            throw vivarium::ValidationException("Object ID " + std::to_string(cmd.object_id) + " does not exist.");
        }
        if (std::isnan(cmd.dx) || std::isnan(cmd.dy) || std::isnan(cmd.dz))
        {
            throw vivarium::ValidationException("Displacement components cannot be NaN.");
        }

        // Snapshot before applying the in-place position delta.
        record_implicit_undo("Move #" + std::to_string(cmd.object_id));
        it->position.x += cmd.dx;
        it->position.y += cmd.dy;
        it->position.z += cmd.dz;
    }

    /// @brief Renames an existing scene object to the trimmed `cmd.new_name`.
    /// @param[in] cmd Target object ID and new display name.
    /// @param[in] ct Cancellation token checked before mutating state.
    void TestCqrsApplication::execute_command(const RenameObjectCommand& cmd, const vivarium::CancellationToken& ct)
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (is_null_or_whitespace(cmd.new_name))
        {
            throw vivarium::ValidationException("NewName must not be empty.");
        }
        auto it = std::ranges::find_if(objects_, [&](const SceneObjectDto& o) { return o.object_id == cmd.object_id; });
        if (it == objects_.end())
        {
            throw vivarium::ValidationException("Object ID " + std::to_string(cmd.object_id) + " does not exist.");
        }
        record_implicit_undo("Rename #" + std::to_string(cmd.object_id));
        it->name = trim_copy(cmd.new_name);
    }

    /// @brief Restores the most recent undo snapshot when outside an open transaction.
    /// @param[in] ct Cancellation token checked before mutating state.
    /// @return `true` when an undo entry was popped and restored; `false` when history is empty.
    bool TestCqrsApplication::execute_command(const UndoCommand&, const vivarium::CancellationToken& ct)
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        // Disallow undoing across an active transaction boundary to preserve atomic rollback semantics.
        if (tx_active_)
        {
            throw vivarium::ValidationException("Cannot invoke undo inside an open transaction.");
        }
        if (undo_stack_.empty())
        {
            return false;
        }
        UndoEntry entry = std::move(undo_stack_.back());
        undo_stack_.pop_back();
        objects_ = std::move(entry.snapshot);
        next_object_id_ = entry.next_id;
        return true;
    }

    /// @brief Allocates a writable 2D `f64` shared-memory tensor and fills it with `cmd.initial_value`.
    /// @param[in] cmd Matrix dimensions and initial scalar fill value.
    /// @param[in] ct Cancellation token checked before allocation.
    /// @return `TensorRef` descriptor pointing at the initialized shared-memory lease.
    vivarium::TensorRef TestCqrsApplication::execute_command(
        const AllocateFieldCommand& cmd, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (cmd.rows <= 0 || cmd.cols <= 0)
        {
            throw vivarium::ValidationException("Rows and Cols must be positive integers.");
        }
        if (host_ == nullptr)
        {
            throw std::runtime_error("VivariumHost is not attached.");
        }
        auto lease = host_->shared_memory().allocate("f64", {cmd.rows, cmd.cols}, /*client_read_only=*/false);
        {
            // Keep the pin scoped so the mapping is unpinned promptly after flushing writes.
            auto pin = lease->pin();
            auto span = pin.span<double>();
            for (double& v : span)
            {
                v = cmd.initial_value;
            }
            lease->flush();
        }
        return lease->descriptor();
    }

    /// @brief Multiplies every element of an existing `f64` lease in place and flushes the mapping.
    /// @param[in] cmd Target lease ID and multiplicative factor.
    /// @param[in] ct Cancellation token checked before pinning the lease.
    void TestCqrsApplication::execute_command(const ApplyFieldScaleCommand& cmd, const vivarium::CancellationToken& ct)
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        auto lease = require_lease(cmd.lease_id);
        auto pin = lease->pin();
        auto span = pin.span<double>();
        for (double& v : span)
        {
            v *= cmd.factor;
        }
        lease->flush();
    }

    /// @brief Allocates a writable 1D `u8` shared-memory buffer and initializes every byte to `cmd.fill_value`.
    /// @param[in] cmd Requested byte length and fill value.
    /// @param[in] ct Cancellation token checked before allocation.
    /// @return `TensorRef` descriptor pointing at the initialized raw byte lease.
    vivarium::TensorRef TestCqrsApplication::execute_command(
        const AllocateRawBytesCommand& cmd, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (cmd.byte_length < 0)
        {
            throw vivarium::ValidationException("ByteLength must be non-negative.");
        }
        if (host_ == nullptr)
        {
            throw std::runtime_error("VivariumHost is not attached.");
        }
        auto lease = host_->shared_memory().allocate("u8", {cmd.byte_length}, /*client_read_only=*/false);
        {
            // Pin only for the fill pass and flush before exposing the descriptor to the client.
            auto pin = lease->pin();
            auto span = pin.byte_span();
            for (std::byte& b : span)
            {
                b = static_cast<std::byte>(cmd.fill_value);
            }
            lease->flush();
        }
        return lease->descriptor();
    }

    /// @brief Waits for `cmd.duration_ms` milliseconds using the cancellation token's wait primitive.
    /// @param[in] cmd Non-negative wait duration in milliseconds.
    /// @param[in] ct Cancellation token that interrupts the wait early if triggered.
    /// @return `cmd.duration_ms` when the wait finishes without cancellation.
    std::int32_t TestCqrsApplication::execute_command(
        const SimulateSlowCommand& cmd, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (cmd.duration_ms < 0)
        {
            throw vivarium::ValidationException("DurationMs must be non-negative.");
        }
        if (!ct.wait_for(std::chrono::milliseconds(cmd.duration_ms)))
        {
            throw vivarium::OperationCancelledException();
        }
        return cmd.duration_ms;
    }

    /// @brief Returns either all live scene objects or only those matching `q.filter_kind`.
    /// @param[in] q Query specifying an optional entity-kind filter.
    /// @param[in] ct Cancellation token checked before scanning objects.
    /// @return Copy of matching `SceneObjectDto` records.
    std::vector<SceneObjectDto> TestCqrsApplication::execute_query(
        const GetObjectsQuery& q, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (!q.filter_kind.has_value())
        {
            return objects_;
        }
        std::vector<SceneObjectDto> filtered;
        for (const SceneObjectDto& obj : objects_)
        {
            if (obj.kind == *q.filter_kind)
            {
                filtered.push_back(obj);
            }
        }
        return filtered;
    }

    /// @brief Projects the undo stack into a vector of entry labels.
    /// @param[in] ct Cancellation token checked before reading history.
    /// @return Ordered labels from oldest entry to most recent.
    std::vector<std::string> TestCqrsApplication::execute_query(
        const GetHistoryQuery&, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        std::vector<std::string> labels;
        labels.reserve(undo_stack_.size());
        for (const UndoEntry& e : undo_stack_)
        {
            labels.push_back(e.label);
        }
        return labels;
    }

    /// @brief Scans an active `f64` lease and computes element count, min, max, sum, and mean.
    /// @param[in] q Query identifying the target shared-memory lease.
    /// @param[in] ct Cancellation token checked before pinning the lease.
    /// @return Aggregated `FieldStatsDto` (all zeros for an empty tensor).
    FieldStatsDto TestCqrsApplication::execute_query(
        const ComputeFieldStatsQuery& q, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        auto lease = require_lease(q.lease_id);
        auto pin = lease->pin();
        auto span = pin.span<double>();
        if (span.empty())
        {
            return FieldStatsDto{0, 0.0, 0.0, 0.0, 0.0};
        }
        double min_v = span[0];
        double max_v = span[0];
        double sum = 0.0;
        for (double v : span)
        {
            min_v = std::min(v, min_v);
            max_v = std::max(v, max_v);
            sum += v;
        }
        const auto count = static_cast<std::int32_t>(span.size());
        return FieldStatsDto{count, min_v, max_v, sum, sum / static_cast<double>(span.size())};
    }

    /// @brief Sums all bytes in an active raw byte lease as unsigned 8-bit values.
    /// @param[in] q Query identifying the target shared-memory lease.
    /// @param[in] ct Cancellation token checked before pinning the lease.
    /// @return Accumulated unsigned byte checksum.
    std::int64_t TestCqrsApplication::execute_query(
        const ChecksumRawBytesQuery& q, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        auto lease = require_lease(q.lease_id);
        auto pin = lease->pin();
        auto span = pin.byte_span();
        std::int64_t sum = 0;
        for (std::byte b : span)
        {
            sum += static_cast<std::uint8_t>(b);
        }
        return sum;
    }

    /// @brief Starts a single non-nested transaction by capturing the current scene state for rollback or commit.
    /// @param[in] label Transaction label pushed to the undo stack if committed.
    /// @return Owning pointer to an `ActiveTxState` RAII guard.
    std::unique_ptr<vivarium::ITransactionScope> TestCqrsApplication::begin_transaction(
        std::string_view label, const vivarium::CancellationToken&
    )
    {
        verify_thread_affinity();
        if (tx_active_)
        {
            throw vivarium::TransactionAbortedException("A transaction is already active.");
        }
        tx_active_ = true;
        // Snapshot objects_ and next_object_id_ so individual commands skip implicit undo entries while tx_active_.
        return std::make_unique<ActiveTxState>(*this, std::string(label), objects_, next_object_id_);
    }

    /// @brief Stores the pre-transaction snapshot bound to an open transaction scope.
    /// @param[in,out] app Owning application instance guarded by this transaction.
    /// @param[in] label Label to record on the undo stack if committed.
    /// @param[in] pre_snapshot Copy of `objects_` captured before the transaction started.
    /// @param[in] pre_next_id Value of `next_object_id_` captured before the transaction started.
    TestCqrsApplication::ActiveTxState::ActiveTxState(
        TestCqrsApplication& app, std::string label, std::vector<SceneObjectDto> pre_snapshot, std::int32_t pre_next_id
    ) :
        app_(app),
        label_(std::move(label)),
        pre_snapshot_(std::move(pre_snapshot)),
        pre_next_id_(pre_next_id)
    {
    }

    /// @brief Restores the pre-transaction snapshot if `commit()` was never called and clears `tx_active_`.
    TestCqrsApplication::ActiveTxState::~ActiveTxState()
    {
        try
        {
            app_.verify_thread_affinity();
            // Any exit path without commit() rolls back all mutations made inside the transaction.
            if (!committed_)
            {
                app_.objects_ = std::move(pre_snapshot_);
                app_.next_object_id_ = pre_next_id_;
            }
            app_.tx_active_ = false;
        }
        catch (...)
        {
            // Never allow an exception to escape a destructor.
            app_.tx_active_ = false;
        }
    }

    /// @brief Commits the transaction by collapsing its mutations into a single undo entry.
    void TestCqrsApplication::ActiveTxState::commit(const vivarium::CancellationToken&)
    {
        app_.verify_thread_affinity();
        committed_ = true;
        app_.undo_stack_.push_back(UndoEntry{std::move(label_), std::move(pre_snapshot_), pre_next_id_});
    }

    /// @brief Enforces dispatcher thread affinity when `expected_thread_id_` was configured.
    void TestCqrsApplication::verify_thread_affinity() const
    {
        if (expected_thread_id_.has_value() && std::this_thread::get_id() != *expected_thread_id_)
        {
            throw std::runtime_error("Thread affinity violation in TestCqrsApplication.");
        }
    }

    /// @brief Records a pre-mutation undo entry unless a transaction is already capturing the outer snapshot.
    /// @param[in] label Descriptive label for the undo stack entry.
    void TestCqrsApplication::record_implicit_undo(std::string_view label)
    {
        if (!tx_active_)
        {
            undo_stack_.push_back(UndoEntry{std::string(label), objects_, next_object_id_});
        }
    }

    /// @brief Looks up an active shared-memory lease from the attached host and throws if unavailable.
    /// @param[in] lease_id Identifier of the lease to resolve.
    /// @return Active `MemoryLease` shared pointer.
    std::shared_ptr<vivarium::MemoryLease> TestCqrsApplication::require_lease(std::string_view lease_id) const
    {
        if (host_ == nullptr)
        {
            throw std::runtime_error("VivariumHost is not attached.");
        }
        auto lease = host_->shared_memory().try_get_lease(lease_id);
        if (!lease)
        {
            throw vivarium::SharedMemoryException("Shared-memory lease '" + std::string(lease_id) + "' is not active.");
        }
        return lease;
    }

}  // namespace vivarium_test_host
