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

namespace vivarium_test_host
{

    class TestCqrsApplication
    {
    public:
        explicit TestCqrsApplication(std::optional<std::thread::id> expected_thread_id = std::nullopt);

        void set_host(vivarium::VivariumHost* host) noexcept { host_ = host; }

        [[nodiscard]] vivarium::Contract build_contract();

        SceneObjectDto execute_command(const CreateObjectCommand& cmd, const vivarium::CancellationToken& ct);
        void execute_command(const MoveObjectCommand& cmd, const vivarium::CancellationToken& ct);
        void execute_command(const RenameObjectCommand& cmd, const vivarium::CancellationToken& ct);
        bool execute_command(const UndoCommand& cmd, const vivarium::CancellationToken& ct);
        vivarium::TensorRef execute_command(const AllocateFieldCommand& cmd, const vivarium::CancellationToken& ct);
        void execute_command(const ApplyFieldScaleCommand& cmd, const vivarium::CancellationToken& ct);
        vivarium::TensorRef execute_command(const AllocateRawBytesCommand& cmd, const vivarium::CancellationToken& ct);
        std::int32_t execute_command(const SimulateSlowCommand& cmd, const vivarium::CancellationToken& ct);

        std::vector<SceneObjectDto> execute_query(const GetObjectsQuery& q, const vivarium::CancellationToken& ct);
        std::vector<std::string> execute_query(const GetHistoryQuery& q, const vivarium::CancellationToken& ct);
        FieldStatsDto execute_query(const ComputeFieldStatsQuery& q, const vivarium::CancellationToken& ct);
        std::int64_t execute_query(const ChecksumRawBytesQuery& q, const vivarium::CancellationToken& ct);

        std::unique_ptr<vivarium::ITransactionScope> begin_transaction(
            std::string_view label, const vivarium::CancellationToken& ct
        );

    private:
        struct UndoEntry
        {
            std::string label;
            std::vector<SceneObjectDto> snapshot;
            std::int32_t next_id = 1;
        };

        class ActiveTxState final : public vivarium::ITransactionScope
        {
        public:
            ActiveTxState(
                TestCqrsApplication& app,
                std::string label,
                std::vector<SceneObjectDto> pre_snapshot,
                std::int32_t pre_next_id
            );
            ~ActiveTxState() override;

            void commit(const vivarium::CancellationToken& ct) override;

        private:
            TestCqrsApplication& app_;
            std::string label_;
            std::vector<SceneObjectDto> pre_snapshot_;
            std::int32_t pre_next_id_;
            bool committed_ = false;
        };

        void verify_thread_affinity() const;
        void record_implicit_undo(std::string_view label);
        std::shared_ptr<vivarium::MemoryLease> require_lease(std::string_view lease_id) const;

        std::optional<std::thread::id> expected_thread_id_;
        vivarium::VivariumHost* host_ = nullptr;
        std::vector<SceneObjectDto> objects_;
        std::vector<UndoEntry> undo_stack_;
        std::int32_t next_object_id_ = 1;
        bool tx_active_ = false;
    };

}  // namespace vivarium_test_host
