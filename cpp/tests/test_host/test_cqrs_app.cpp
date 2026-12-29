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

        bool is_null_or_whitespace(std::string_view s) noexcept
        {
            return std::ranges::all_of(s, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
        }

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

    TestCqrsApplication::TestCqrsApplication(std::optional<std::thread::id> expected_thread_id) :
        expected_thread_id_(expected_thread_id)
    {
    }

    vivarium::Contract TestCqrsApplication::build_contract()
    {
        vivarium::TypedContractBuilder<TestCqrsApplication> builder(*this, "sample_app");
        builder.command<CreateObjectCommand>("scene.create_object")
            .command<MoveObjectCommand>("scene.move_object")
            .command<RenameObjectCommand>("scene.rename_object")
            .command<UndoCommand>("scene.undo")
            .query<GetObjectsQuery>("scene.get_objects")
            .query<GetHistoryQuery>("scene.get_history")
            .command<AllocateFieldCommand>("field.allocate_field")
            .command<ApplyFieldScaleCommand>("field.apply_scale")
            .query<ComputeFieldStatsQuery>("field.compute_stats")
            .command<AllocateRawBytesCommand>("field.allocate_raw_bytes")
            .query<ChecksumRawBytesQuery>("field.checksum_raw_bytes")
            .command<SimulateSlowCommand>("compute.simulate_slow")
            .event<ObjectCreatedEvent>("scene.object_created");
        return builder.build();
    }

    SceneObjectDto TestCqrsApplication::execute_command(
        const CreateObjectCommand& cmd, const vivarium::CancellationToken& ct
    )
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
        if (is_null_or_whitespace(cmd.name))
        {
            throw vivarium::ValidationException("Object name must not be empty.");
        }

        const std::string trimmed = trim_copy(cmd.name);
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

        record_implicit_undo("Move #" + std::to_string(cmd.object_id));
        it->position.x += cmd.dx;
        it->position.y += cmd.dy;
        it->position.z += cmd.dz;
    }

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

    bool TestCqrsApplication::execute_command(const UndoCommand&, const vivarium::CancellationToken& ct)
    {
        verify_thread_affinity();
        ct.throw_if_cancelled();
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
        return std::make_unique<ActiveTxState>(*this, std::string(label), objects_, next_object_id_);
    }

    TestCqrsApplication::ActiveTxState::ActiveTxState(
        TestCqrsApplication& app, std::string label, std::vector<SceneObjectDto> pre_snapshot, std::int32_t pre_next_id
    ) :
        app_(app),
        label_(std::move(label)),
        pre_snapshot_(std::move(pre_snapshot)),
        pre_next_id_(pre_next_id)
    {
    }

    TestCqrsApplication::ActiveTxState::~ActiveTxState()
    {
        try
        {
            app_.verify_thread_affinity();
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

    void TestCqrsApplication::ActiveTxState::commit(const vivarium::CancellationToken&)
    {
        app_.verify_thread_affinity();
        committed_ = true;
        app_.undo_stack_.push_back(UndoEntry{std::move(label_), std::move(pre_snapshot_), pre_next_id_});
    }

    void TestCqrsApplication::verify_thread_affinity() const
    {
        if (expected_thread_id_.has_value() && std::this_thread::get_id() != *expected_thread_id_)
        {
            throw std::runtime_error("Thread affinity violation in TestCqrsApplication.");
        }
    }

    void TestCqrsApplication::record_implicit_undo(std::string_view label)
    {
        if (!tx_active_)
        {
            undo_stack_.push_back(UndoEntry{std::string(label), objects_, next_object_id_});
        }
    }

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
