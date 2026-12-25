#include "NpcSyncFix.h"

#include "STRPMTransport.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

namespace OStimTogether
{
    namespace
    {
        constexpr std::string_view kPrefix = "NPCSYNC|";
        constexpr float kMaxSyncDistSq = 2800.0f * 2800.0f; // ~40m
        constexpr float kDynMatchDistSq = 750.0f * 750.0f;  // ~10.5m
        constexpr std::uint64_t kCooldownMs = 4000;
        constexpr std::uint64_t kStuckThresholdMs = 5000;
        constexpr std::uint64_t kRagdollThresholdMs = 1500;
        constexpr std::uint64_t kDeadGuardMs = 60000;

        std::uint64_t NowMs()
        {
            using namespace std::chrono;
            return static_cast<std::uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        }

        bool IsPlayerOrProxy(RE::Actor* actor, RE::PlayerCharacter* player)
        {
            if (!actor || actor == player || actor->IsPlayerRef()) {
                return true;
            }
            if (auto* base = actor->GetActorBase()) {
                if (base->GetFormID() == 0x00000007u) {
                    return true;
                }
            }
            return false;
        }

        bool IsActorBusyOrInOStim(RE::Actor* actor)
        {
            if (!actor) {
                return true;
            }
            // OStim disables standard actor AI during scenes
            if (!actor->IsAIEnabled()) {
                return true;
            }
            if (actor->IsInKillMove()) {
                return true;
            }
            if (auto* topicMgr = RE::MenuTopicManager::GetSingleton()) {
                if (topicMgr->speaker.get().get() == actor) {
                    return true;
                }
            }
            return false;
        }
    }

    NpcSyncFix& NpcSyncFix::GetSingleton()
    {
        static NpcSyncFix instance;
        return instance;
    }

    void NpcSyncFix::Initialize()
    {
        if (_initialized.exchange(true)) {
            return;
        }

        _worker = std::jthread([this](std::stop_token st) {
            WorkerLoop(st);
        });

        SKSE::log::info("OSTNET NPCSYNC initialized (auto AI/enemy/anti-ragdoll sync active)");
    }

    void NpcSyncFix::Shutdown()
    {
        if (_worker.joinable()) {
            _worker.request_stop();
            _worker.join();
        }
    }

    void NpcSyncFix::WorkerLoop(std::stop_token st)
    {
        while (!st.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1800));
            if (st.stop_requested()) {
                break;
            }

            if (auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([this]() {
                    RunMainThreadTick();
                });
            }
        }
    }

    void NpcSyncFix::RunMainThreadTick()
    {
        auto* ui = RE::UI::GetSingleton();
        if (ui && ui->GameIsPaused()) {
            return;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* processLists = RE::ProcessLists::GetSingleton();
        if (!player || !processLists || !player->Is3DLoaded()) {
            return;
        }

        // Isolate completely if player is in an OStim scene (AI disabled)
        if (!player->IsAIEnabled()) {
            return;
        }

        const auto now = NowMs();
        const auto playerPos = player->GetPosition();

        struct Entry
        {
            RE::FormID formID{ 0 };
            RE::FormID baseID{ 0 };
            RE::FormID targetID{ 0 };
            int x{ 0 };
            int y{ 0 };
            int z{ 0 };
            bool needsEval{ false };
        };

        std::vector<Entry> entries;
        entries.reserve(8);

        {
            std::scoped_lock lock(_mutex);

            for (auto it = _deadGuardUntil.begin(); it != _deadGuardUntil.end();) {
                if (now >= it->second) {
                    it = _deadGuardUntil.erase(it);
                } else {
                    ++it;
                }
            }

            for (auto& handle : processLists->highActorHandles) {
                auto actorPtr = handle.get();
                auto* actor = actorPtr.get();
                if (!actor || IsPlayerOrProxy(actor, player)) {
                    continue;
                }

                const auto formID = actor->GetFormID();
                if (formID == 0) {
                    continue;
                }

                if (actor->IsDead()) {
                    _deadGuardUntil[formID] = now + kDeadGuardMs;
                    _tracked.erase(formID);
                    continue;
                }

                if (_deadGuardUntil.contains(formID)) {
                    continue;
                }

                if (actor->IsDisabled() || !actor->Is3DLoaded() || IsActorBusyOrInOStim(actor)) {
                    continue;
                }

                const auto pos = actor->GetPosition();
                if (playerPos.GetSquaredDistance(pos) > kMaxSyncDistSq) {
                    continue;
                }

                auto& tr = _tracked[formID];
                bool fixedLocally = false;

                // 1. Anti-ragdoll for live NPCs stuck knocked down/floating outside combat
                auto* actorState = actor->AsActorState();
                if (!actor->IsInCombat() && actorState && actorState->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) {
                    if (tr.ragdollSinceMs == 0) {
                        tr.ragdollSinceMs = now;
                    } else if (now - tr.ragdollSinceMs >= kRagdollThresholdMs && now >= tr.cooldownUntilMs) {
                        actorState->actorState1.knockState = RE::KNOCK_STATE_ENUM::kNormal;
                        actor->NotifyAnimationGraph("GetUpBegin");
                        actor->EvaluatePackage(false, false);
                        tr.cooldownUntilMs = now + kCooldownMs;
                        tr.ragdollSinceMs = 0;
                        fixedLocally = true;
                    }
                } else {
                    tr.ragdollSinceMs = 0;
                }

                // 2. Stuck movement watchdog (e.g. Jarl stuck on throne/door while trying to move)
                if (!actor->IsInCombat() && actor->IsMoving()) {
                    const float movedSq = tr.lastPos.GetSquaredDistance(pos);
                    if (movedSq < 400.0f) { // < 20 units
                        if (tr.stuckSinceMs == 0) {
                            tr.stuckSinceMs = now;
                        } else if (now - tr.stuckSinceMs >= kStuckThresholdMs && now >= tr.cooldownUntilMs) {
                            actor->EvaluatePackage(false, false);
                            tr.cooldownUntilMs = now + kCooldownMs;
                            tr.stuckSinceMs = 0;
                            fixedLocally = true;
                        }
                    } else {
                        tr.stuckSinceMs = now;
                    }
                } else {
                    tr.stuckSinceMs = 0;
                }
                tr.lastPos = pos;

                // 3. Collect combat/active sync state
                RE::FormID targetID = 0;
                if (actor->IsInCombat()) {
                    if (auto targetPtr = actor->GetActorRuntimeData().currentCombatTarget.get()) {
                        if (!targetPtr->IsDead()) {
                            targetID = targetPtr->GetFormID();
                        }
                    }
                }

                if ((targetID != 0 || fixedLocally) && entries.size() < 8) {
                    RE::FormID baseID = 0;
                    if (auto* base = actor->GetActorBase()) {
                        baseID = base->GetFormID();
                    }
                    entries.push_back(Entry{
                        formID,
                        baseID,
                        targetID,
                        static_cast<int>(pos.x),
                        static_cast<int>(pos.y),
                        static_cast<int>(pos.z),
                        fixedLocally
                    });
                }
            }
        }

        if (entries.empty() || !STRPMTransport::GetSingleton().IsRunning()) {
            return;
        }

        std::ostringstream oss;
        oss << kPrefix << (++_txSeq);
        for (const auto& e : entries) {
            char buf[96]{};
            std::snprintf(
                buf,
                sizeof(buf),
                "|%08X,%08X,%08X,%d,%d,%d,%d",
                e.formID,
                e.baseID,
                e.targetID,
                e.x,
                e.y,
                e.z,
                e.needsEval ? 1 : 0);
            oss << buf;
        }

        const auto payload = oss.str();
        const std::size_t stateHash = std::hash<std::string_view>{}(
            std::string_view(payload).substr(payload.find('|') + 1));
        if (stateHash == _lastPayloadHash) {
            return;
        }
        _lastPayloadHash = stateHash;

        STRPMTransport::GetSingleton().Send(payload);
    }

    bool NpcSyncFix::TryHandleNetworkMessage(std::string_view payload)
    {
        if (!payload.starts_with(kPrefix)) {
            return false;
        }

        std::string copy(payload.substr(kPrefix.size()));
        auto* tasks = SKSE::GetTaskInterface();
        if (!tasks) {
            return true;
        }

        tasks->AddTask([this, msg = std::move(copy)]() {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* processLists = RE::ProcessLists::GetSingleton();
            if (!player || !processLists || !player->IsAIEnabled()) {
                return;
            }

            std::istringstream iss(msg);
            std::string token;
            if (!std::getline(iss, token, '|')) {
                return;
            }

            const auto seq = static_cast<std::uint32_t>(std::strtoul(token.c_str(), nullptr, 10));
            if (seq != 0 && seq <= _lastRxSeq && (_lastRxSeq - seq) < 1000) {
                return;
            }
            _lastRxSeq = seq;

            const auto now = NowMs();
            const auto playerPos = player->GetPosition();

            while (std::getline(iss, token, '|')) {
                unsigned int formID = 0;
                unsigned int baseID = 0;
                unsigned int targetID = 0;
                int x = 0;
                int y = 0;
                int z = 0;
                int needsEval = 0;

                if (std::sscanf(
                        token.c_str(),
                        "%x,%x,%x,%d,%d,%d,%d",
                        &formID,
                        &baseID,
                        &targetID,
                        &x,
                        &y,
                        &z,
                        &needsEval) != 7) {
                    continue;
                }

                RE::Actor* actor = nullptr;
                const bool isDynamic = ((formID & 0xFF000000u) == 0xFF000000u);

                if (!isDynamic && formID != 0) {
                    actor = RE::TESForm::LookupByID<RE::Actor>(formID);
                }

                // Dynamic 0xFF ambush enemy match by BaseID + proximity
                if (!actor && isDynamic && baseID != 0 && baseID != 0x00000007u) {
                    const RE::NiPoint3 remotePos(
                        static_cast<float>(x),
                        static_cast<float>(y),
                        static_cast<float>(z));
                    float bestDistSq = kDynMatchDistSq;

                    for (auto& handle : processLists->highActorHandles) {
                        auto candPtr = handle.get();
                        auto* cand = candPtr.get();
                        if (!cand || IsPlayerOrProxy(cand, player) || cand->IsDead()) {
                            continue;
                        }
                        auto* candBase = cand->GetActorBase();
                        if (!candBase || candBase->GetFormID() != baseID) {
                            continue;
                        }
                        const float dSq = cand->GetPosition().GetSquaredDistance(remotePos);
                        if (dSq < bestDistSq) {
                            bestDistSq = dSq;
                            actor = cand;
                        }
                    }
                }

                if (!actor || IsPlayerOrProxy(actor, player) || actor->IsDead()) {
                    continue;
                }

                const auto localID = actor->GetFormID();
                {
                    std::scoped_lock lock(_mutex);
                    if (_deadGuardUntil.contains(localID)) {
                        continue;
                    }
                    auto& tr = _tracked[localID];
                    if (now < tr.cooldownUntilMs) {
                        continue;
                    }
                    tr.cooldownUntilMs = now + kCooldownMs;
                }

                if (IsActorBusyOrInOStim(actor)) {
                    continue;
                }

                // 1. Reveal disabled enemy if active on peer
                if (actor->IsDisabled()) {
                    if (actor->IsHostileToActor(player) || targetID != 0) {
                        actor->Enable(false);
                        actor->EvaluatePackage(false, false);
                    }
                    continue;
                }

                if (!actor->Is3DLoaded() ||
                    playerPos.GetSquaredDistance(actor->GetPosition()) > kMaxSyncDistSq) {
                    continue;
                }

                // 2. Sync AI package / unstick
                if (needsEval != 0 && !actor->IsInCombat()) {
                    if (auto* actorState = actor->AsActorState()) {
                        if (actorState->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) {
                            actorState->actorState1.knockState = RE::KNOCK_STATE_ENUM::kNormal;
                            actor->NotifyAnimationGraph("GetUpBegin");
                        }
                    }
                    actor->EvaluatePackage(false, false);
                }

                // 3. Sync combat target safely (only if already hostile or in combat)
                if (targetID != 0 && (actor->IsHostileToActor(player) || actor->IsInCombat())) {
                    RE::Actor* targetActor = nullptr;
                    if ((targetID & 0xFF000000u) == 0xFF000000u) {
                        targetActor = player;
                    } else {
                        targetActor = RE::TESForm::LookupByID<RE::Actor>(targetID);
                    }

                    if (targetActor && !targetActor->IsDead() && targetActor != actor) {
                        auto currentTarget = actor->GetActorRuntimeData().currentCombatTarget.get();
                        if (currentTarget.get() != targetActor) {
                            actor->StartCombat(targetActor);
                        }
                    }
                }
            }
        });

        return true;
    }
}


#include <Windows.h>
namespace spdlog::details::os {
    void utf8_to_wstrbuf(fmt::basic_string_view<char> str, fmt::basic_memory_buffer<wchar_t, 250>& dest) {
        if (str.size() == 0) { dest.resize(0); return; }
        int len = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
        if (len > 0) {
            dest.resize(static_cast<std::size_t>(len));
            MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), dest.data(), len);
        } else { dest.resize(0); }
    }
}
