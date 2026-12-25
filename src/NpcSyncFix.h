#pragma once

#include "PCH.h"

namespace OStimTogether
{
    class NpcSyncFix
    {
    public:
        static NpcSyncFix& GetSingleton();

        void Initialize();
        void Shutdown();
        bool TryHandleNetworkMessage(std::string_view payload);

    private:
        NpcSyncFix() = default;
        ~NpcSyncFix() { Shutdown(); }

        NpcSyncFix(const NpcSyncFix&) = delete;
        NpcSyncFix& operator=(const NpcSyncFix&) = delete;

        void WorkerLoop(std::stop_token st);
        void RunMainThreadTick();

        std::jthread _worker;
        std::atomic<bool> _initialized{ false };
        std::uint32_t _txSeq{ 0 };
        std::uint32_t _lastRxSeq{ 0 };
        std::size_t _lastPayloadHash{ 0 };

        struct TrackedNpc
        {
            RE::NiPoint3 lastPos{};
            std::uint64_t stuckSinceMs{ 0 };
            std::uint64_t cooldownUntilMs{ 0 };
            std::uint64_t ragdollSinceMs{ 0 };
        };

        std::mutex _mutex;
        std::unordered_map<RE::FormID, TrackedNpc> _tracked;
        std::unordered_map<RE::FormID, std::uint64_t> _deadGuardUntil;
    };
}
