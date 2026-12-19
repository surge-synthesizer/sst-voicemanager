/*
 * sst-voicemanager - a header only library providing synth
 * voice management in response to midi and clap event streams
 * with support for a variety of play, trigger, and midi nodes
 *
 * Copyright 2023-2024, various authors, as described in the GitHub
 * transaction log.
 *
 * sst-voicemanager is released under the MIT license, available
 * as LICENSE.md in the root of this repository.
 *
 * All source in sst-voicemanager available at
 * https://github.com/surge-synthesizer/sst-voicemanager
 */

#ifndef INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_IMPL_H
#define INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_IMPL_H

#include <type_traits>

#include "voicemanager_constraints.h"
#include <sst/cpputils/small_hash_map.h>

#include <iostream>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace sst::voicemanager
{
static constexpr bool vmLog{false};
#define VML(...)                                                                                   \
    {                                                                                              \
        if constexpr (vmLog)                                                                       \
        {                                                                                          \
            std::cout << __FILE__ << ":" << __LINE__ << " " << __VA_ARGS__ << std::endl;           \
        }                                                                                          \
    }

template <typename Cfg, typename Responder, typename MonoResponder>
struct VoiceManager<Cfg, Responder, MonoResponder>::Details
{
    VoiceManager<Cfg, Responder, MonoResponder> &vm;
    Details(VoiceManager<Cfg, Responder, MonoResponder> &in) : vm(in)
    {
        std::fill(lastPBByChannel.begin(), lastPBByChannel.end(), 0);
        std::fill(sustainOn.begin(), sustainOn.end(), false);

        // try_emplace constructs the (large) per-port key-state in place in the map node; never
        // `keyStateByPort[0] = {}`, which would materialize a ~1MB keyState_t temporary on the
        // stack and overflow small (e.g. Windows 1MB) stacks.
        guaranteePort(0);
        guaranteeGroup(0);
    }

    int64_t mostRecentVoiceCounter{1};
    int64_t mostRecentTransactionID{1};

    struct VoiceInfo
    {
        int16_t port{0}, channel{0}, key{0};
        int32_t noteId{-1}; // The note id is the id of the current playing note. In poly mode it is
                            // same as voice id while gated
        int32_t voiceId{
            -1}; // The voice id is the id of the current voice. When voices are re-cycled in legato
                 // and piano modes it can differ from note id. It is used for clap polymod.

        static constexpr size_t noteIdStackSize{256};
        std::array<int32_t, noteIdStackSize> noteIdStack{};
        size_t noteIdStackPos{0};

        int16_t originalPort{0}, originalChannel{0}, originalKey{0};

        int64_t voiceCounter{0}, transactionId{0};

        bool gated{false};
        bool gatedDueToSustain{false};

        uint64_t polyGroup{0};

        bool alreadyStole{false};
        typename Cfg::voice_t *activeVoiceCookie{nullptr};

        bool matches(int16_t pt, int16_t ch, int16_t k, int32_t nid)
        {
            auto res = (activeVoiceCookie != nullptr);
            res = res && (pt == -1 || port == -1 || pt == port);
            res = res && (ch == -1 || channel == -1 || ch == channel);
            res = res && (k == -1 || key == -1 || k == key);
            if (nid != -1 && noteId != -1)
            {
                bool anyMatch{false};
                for (auto i = 0U; i < noteIdStackPos; ++i)
                    anyMatch = anyMatch || (noteIdStack[i] == nid);
                res = res && anyMatch;
            }
            return res;
        }

        bool matchesVoiceId(int32_t vid)
        {
            auto res = (activeVoiceCookie != nullptr);
            res = res && (vid == -1 || voiceId == -1 || vid == voiceId);
            return res;
        }

        void snapOriginalToCurrent()
        {
            originalPort = port;
            originalChannel = channel;
            originalKey = key;
        }

        void removeNoteIdFromStack(int32_t nid)
        {
            VML("- Remove note id from stack " << nid << " " << this);
            int shift{0};
            for (auto i = 0U; i < noteIdStackPos; ++i)
            {
                VML("   - NIDSTack at " << i << " " << noteIdStack[i] << " " << nid
                                        << " shift=" << shift);
                if (noteIdStack[i] == nid)
                {
                    shift = 1;
                }
                else
                {
                    noteIdStack[i] = noteIdStack[i + shift];
                }
            }
            noteIdStackPos--;
            if constexpr (vmLog)
            {
                VML("   - NIDSTack pos is now " << noteIdStackPos);
                if (noteIdStackPos > 0 && noteIdStackPos < noteIdStack.size())
                {
                    for (auto i = 0U; i < noteIdStackPos; ++i)
                    {
                        VML("      - " << i << " -> " << noteIdStack[i]);
                    }
                }
            }
        }
    };
    std::array<VoiceInfo, Cfg::maxVoiceCount> voiceInfo{};

    // All per-group state in one struct keyed by a single map, rather than six parallel
    // maps. One hash lookup per group touched, atomic group lifecycle, and a single
    // allocator to swap for std::pmr later.
    struct GroupState
    {
        int32_t polyLimit{Cfg::maxVoiceCount};
        int32_t usedVoices{0};
        StealingPriorityMode stealingPriorityMode{StealingPriorityMode::OLDEST};
        MonoPriorityMode monoPriorityMode{MonoPriorityMode::LATEST};
        PlayMode playMode{PlayMode::POLY_VOICES};
        uint64_t playModeFeatures{static_cast<uint64_t>(MonoPlayModeFeatures::NONE)};
        RepeatedKeyMode repeatedKeyMode{RepeatedKeyMode::MULTI_VOICE};
        // A voice counts against this group and every ancestor up the parent chain.
        // Default makes every new group a root, preserving flat behavior.
        uint64_t parentGroup{noPolyphonyGroupParent};
    };
    std::unordered_map<uint64_t, GroupState> groups{};

    GroupState &group(uint64_t id) { return groups.at(id); }
    const GroupState &group(uint64_t id) const { return groups.at(id); }

    // Walk g up the parent chain; true if ancestor is hit (g itself counts), false on
    // reaching a root. Depth cap defends against a malformed cycle.
    bool isDescendantOrSelf(uint64_t g, uint64_t ancestor) const
    {
        size_t guard{0};
        for (uint64_t c = g; c != noPolyphonyGroupParent; c = group(c).parentGroup)
        {
            if (c == ancestor)
                return true;
            if (++guard > groups.size() + 1)
                break;
        }
        return false;
    }

    // A voice in `leaf` counts against leaf and every ancestor; walk the chain applying
    // delta to each usedVoices. Mirrors how totalUsedVoices is kept, one level up per hop.
    void adjustSubtreeUsedVoices(uint64_t leaf, int32_t delta)
    {
        size_t guard{0};
        for (uint64_t g = leaf; g != noPolyphonyGroupParent; g = group(g).parentGroup)
        {
            group(g).usedVoices += delta;
            if (++guard > groups.size() + 1)
                break;
        }
    }

    // True if any group names groupId as its parent.
    bool hasChildren(uint64_t groupId) const
    {
        for (const auto &[id, gs] : groups)
            if (gs.parentGroup == groupId)
                return true;
        return false;
    }

    // Rebuild every group's subtree-inclusive usedVoices from a scan of active voices.
    // Called after a reparent, whose effect on the subtree counts cannot be applied
    // incrementally.
    void recomputeUsedVoices()
    {
        for (auto &[id, gs] : groups)
            gs.usedVoices = 0;
        for (const auto &vi : voiceInfo)
        {
            if (!vi.activeVoiceCookie)
                continue;
            adjustSubtreeUsedVoices(vi.polyGroup, 1);
        }
    }

    int32_t totalUsedVoices{0};

    struct IndividualKeyState
    {
        int64_t transaction{0};
        float inceptionVelocity{0.f};
        bool heldBySustain{false};
    };
    // Assume a single p/c/k participates in no more than this many polygroups before the
    // per-key store spills to the heap (after which it stays grown). Exceeding it just costs one
    // allocation on that key, not correctness. This is multiplied across 16x128 cells per port,
    // so it dominates per-port memory (~560KB/port at 4).
    static constexpr size_t keyStateInlineGroups{4};
    using keyGroupMap_t =
        sst::cpputils::SmallHashMap<uint64_t, IndividualKeyState, keyStateInlineGroups>;
    using keyState_t = std::array<std::array<keyGroupMap_t, 128>, 16>;
    std::unordered_map<int32_t, keyState_t> keyStateByPort{};

    // Per-transaction scratch for note on/off. Single-threaded and non-re-entrant, so these
    // live here and are clear()ed per call rather than allocated as locals; bounded by
    // maxVoiceCount, so the inline buffer never spills.
    sst::cpputils::SmallHashMap<uint64_t, int32_t, Cfg::maxVoiceCount> createdByPolyGroup;
    sst::cpputils::SmallHashSet<uint64_t, Cfg::maxVoiceCount> monoGroups;
    // piano-mode groups which retriggered a voice this note on, and the note id each locked to
    sst::cpputils::SmallHashMap<uint64_t, int32_t, Cfg::maxVoiceCount> retriggerNoteIdByGroup;
    // packed port/channel/key of each voice a wildcard note off matches
    sst::cpputils::SmallHashSet<uint64_t, Cfg::maxVoiceCount> wildcardOffTargets;

    void guaranteeGroup(uint64_t groupId)
    {
        // default-constructs a GroupState (carrying every per-group default) only if absent
        groups.try_emplace(groupId);
    }

    void guaranteePort(int32_t port)
    {
        // pre-allocate the per-port key-state block (a 16x128 array of group maps) only if
        // absent, so the non-blocking note API never has to create it on the fly
        keyStateByPort.try_emplace(port);
    }

    typename VoiceBeginBufferEntry<Cfg>::buffer_t voiceBeginWorkingBuffer{};
    typename VoiceInitBufferEntry<Cfg>::buffer_t voiceInitWorkingBuffer{};
    typename VoiceInitInstructionsEntry<Cfg>::buffer_t voiceInitInstructionsBuffer{};
    std::array<std::array<uint16_t, 128>, 16> midiCCCache{};
    std::array<bool, 16> sustainOn{};
    std::array<int16_t, 16> lastPBByChannel{};

    void doMonoPitchBend(int16_t port, int16_t channel, int16_t pb14bit)
    {
        if (channel >= 0 && channel < static_cast<int16_t>(lastPBByChannel.size()))
            lastPBByChannel[channel] = static_cast<int16_t>(pb14bit - 8192);

        vm.monoResponder.setMIDIPitchBend(channel, pb14bit);
    }

    void doMPEPitchBend(int16_t port, int16_t channel, int16_t pb14bit)
    {
        for (auto &vi : voiceInfo)
        {
            if (vi.matches(port, channel, -1, -1) &&
                vi.gated) // all keys and notes on a channel for midi PB
            {
                vm.responder.setVoiceMIDIMPEChannelPitchBend(vi.activeVoiceCookie, pb14bit);
            }
        }
    }

    void doMonoChannelPressure(int16_t port, int16_t channel, int8_t val)
    {
        vm.monoResponder.setMIDIChannelPressure(channel, val);
    }

    void doMPEChannelPressure(int16_t port, int16_t channel, int8_t val)
    {
        for (auto &vi : voiceInfo)
        {
            if (vi.activeVoiceCookie && vi.port == port && vi.channel == channel && vi.gated)
            {
                vm.responder.setVoiceMIDIMPEChannelPressure(vi.activeVoiceCookie, val);
            }
        }
    }

    void endVoice(typename Cfg::voice_t *v)
    {
        for (auto &vi : voiceInfo)
        {
            if (vi.activeVoiceCookie == v)
            {
                adjustSubtreeUsedVoices(vi.polyGroup, -1);
                --totalUsedVoices;
                VML("  - Ending voice " << vi.activeVoiceCookie << " pg=" << vi.polyGroup
                                        << " used now is " << group(vi.polyGroup).usedVoices << " ("
                                        << totalUsedVoices << ")");
                vi.activeVoiceCookie = nullptr;
            }
        }
    }

    int32_t findNextStealableVoiceInfo(uint64_t polygroup, StealingPriorityMode pm,
                                       bool ignorePolygroup = false)
    {
        int32_t oldestGated{-1}, oldestNonGated{-1};
        int64_t gi{std::numeric_limits<int64_t>::max()}, ngi{gi};
        if (pm == StealingPriorityMode::HIGHEST)
        {
            gi = std::numeric_limits<int64_t>::min();
            ngi = gi;
        }

        VML("- Finding stealable from " << polygroup << " with ignore " << ignorePolygroup);

        for (int32_t vi = 0; vi < static_cast<int32_t>(voiceInfo.size()); ++vi)
        {
            const auto &v = voiceInfo[vi];
            if (!v.activeVoiceCookie)
            {
                continue;
            }
            // polygroup is a steal *scope*: a voice is eligible when its leaf group sits
            // in that scope's subtree (so a parent scope reaches all its descendants).
            // ignorePolygroup keeps the GLOBAL-scope "any voice" behavior. With no
            // hierarchy this is exactly v.polyGroup == polygroup.
            if (!ignorePolygroup && !isDescendantOrSelf(v.polyGroup, polygroup))
            {
                continue;
            }
            if (v.alreadyStole)
            {
                continue;
            }

            VML("   - Considering " << vi << " " << v.key << " " << gi << " " << v.voiceCounter);
            if (v.gated || v.gatedDueToSustain)
            {
                switch (pm)
                {
                case StealingPriorityMode::OLDEST:
                {
                    if (v.voiceCounter < gi)
                    {
                        oldestGated = vi;
                        gi = v.voiceCounter;
                    }
                }
                break;

                case StealingPriorityMode::HIGHEST:
                {
                    if (v.key > gi)
                    {
                        oldestGated = vi;
                        gi = v.key;
                    }
                }
                break;

                case StealingPriorityMode::LOWEST:
                {
                    if (v.key < gi)
                    {
                        oldestGated = vi;
                        gi = v.key;
                    }
                }
                break;
                }
            }
            else
            {
                switch (pm)
                {
                case StealingPriorityMode::OLDEST:
                {
                    if (v.voiceCounter < ngi)
                    {
                        oldestNonGated = vi;
                        ngi = v.voiceCounter;
                    }
                }
                break;

                case StealingPriorityMode::HIGHEST:
                {
                    if (v.key > ngi)
                    {
                        oldestNonGated = vi;
                        ngi = v.key;
                    }
                }
                break;

                case StealingPriorityMode::LOWEST:
                {
                    if (v.key < ngi)
                    {
                        oldestNonGated = vi;
                        ngi = v.key;
                    }
                }
                break;
                }
            }
        }
        if (oldestNonGated >= 0)
        {
            VML("  - Found (ONG) " << oldestGated);
            voiceInfo[oldestNonGated].alreadyStole = true;
            return oldestNonGated;
        }
        if (oldestGated >= 0)
        {
            VML("  - Found (OG) " << oldestGated);
            voiceInfo[oldestGated].alreadyStole = true;
            return oldestGated;
        }
        VML("   - FOUND NO STEALABLE VOICES");
        return -1;
    }

    // Steal up to `count` voices from a group's subtree (findNextStealableVoiceInfo is
    // scope-based: any voice whose leaf isDescendantOrSelf of `group` is eligible), using
    // the group's stealing priority mode and keeping multi-voice notes (shared
    // transactionId) together. Counts off a local tally rather than re-reading usedVoices,
    // since under delayed termination the end callback (which decrements usedVoices) has
    // not run yet.
    void stealVoicesFromGroup(uint64_t group, int32_t count)
    {
        auto pm = this->group(group).stealingPriorityMode;
        auto toSteal = count;
        auto lastToSteal = toSteal + 1;
        while (toSteal > 0 && toSteal != lastToSteal)
        {
            lastToSteal = toSteal;
            auto idx = findNextStealableVoiceInfo(group, pm);
            if (idx >= 0)
            {
                auto &sv = voiceInfo[idx];
                vm.responder.terminateVoice(sv.activeVoiceCookie);
                --toSteal;
                for (auto &v : voiceInfo)
                {
                    if (v.activeVoiceCookie && v.activeVoiceCookie != sv.activeVoiceCookie &&
                        v.transactionId == sv.transactionId)
                    {
                        v.alreadyStole = true;
                        vm.responder.terminateVoice(v.activeVoiceCookie);
                        --toSteal;
                    }
                }
            }
        }
        // findNextStealableVoiceInfo marks alreadyStole; the note-on path clears it during
        // placement but we have no placement, so reset it here for the next pass.
        for (auto &v : voiceInfo)
            v.alreadyStole = false;
    }

    using continuationData_t = typename VoiceInitInstructionsEntry<Cfg>::continuationData_t;

    // Per-transaction scratch for note off (see createdByPolyGroup note above).
    sst::cpputils::SmallHashMap<uint64_t, std::optional<continuationData_t>, Cfg::maxVoiceCount>
        retriggerGroups;
    sst::cpputils::SmallHashSet<uint64_t, Cfg::maxVoiceCount> sustainRetriggerGroups;

    void doMonoRetrigger(int16_t port, uint64_t polyGroup,
                         std::optional<continuationData_t> contData = std::nullopt)
    {
        VML("=== MONO mode voice retrigger or move for " << polyGroup);
        auto &ks = keyStateByPort[port];
        auto ft = group(polyGroup).playModeFeatures;
        int dch{-1}, dk{-1};
        float dvel{0.f};

        auto findBestKey = [&](bool ignoreSustain)
        {
            if (ft & static_cast<uint64_t>(MonoPlayModeFeatures::ON_RELEASE_TO_LATEST))
            {
                int64_t mtx = 0;
                for (int ch = 0; ch < 16; ++ch)
                {
                    for (int k = 0; k < 128; ++k)
                    {
                        auto ksp = ks[ch][k].find(polyGroup);
                        if (ksp != ks[ch][k].end())
                        {
                            const auto [tx, vel, hbs] = ksp->second;
                            if (hbs != ignoreSustain)
                                continue;
                            VML("- Found note " << ch << " " << k << " " << tx << " " << vel << " "
                                                << hbs << " with ignore " << ignoreSustain);
                            if (mtx < tx)
                            {
                                mtx = tx;
                                dch = ch;
                                dk = k;
                                dvel = vel;
                            }
                        }
                    }
                }
            }
            else if (ft & static_cast<uint64_t>(MonoPlayModeFeatures::ON_RELEASE_TO_HIGHEST))
            {
                int64_t mk = 0;
                for (int ch = 0; ch < 16; ++ch)
                {
                    for (int k = 0; k < 128; ++k)
                    {
                        auto ksp = ks[ch][k].find(polyGroup);
                        if (ksp != ks[ch][k].end())
                        {
                            const auto [tx, vel, hbs] = ksp->second;
                            if (hbs != ignoreSustain)
                                continue;
                            if (tx != 0 && k > mk)
                            {
                                mk = k;
                                dch = ch;
                                dk = k;
                                dvel = vel;
                            }
                        }
                    }
                }
            }
            else if (ft & static_cast<uint64_t>(MonoPlayModeFeatures::ON_RELEASE_TO_LOWEST))
            {
                int64_t mk = 1024;
                for (int ch = 0; ch < 16; ++ch)
                {
                    for (int k = 0; k < 128; ++k)
                    {
                        auto ksp = ks[ch][k].find(polyGroup);
                        if (ksp != ks[ch][k].end())
                        {
                            const auto [tx, vel, hbs] = ksp->second;
                            if (hbs != ignoreSustain)
                                continue;
                            if (tx != 0 && k < mk)
                            {
                                mk = k;
                                dch = ch;
                                dk = k;
                                dvel = vel;
                            }
                        }
                    }
                }
            }
            VML("- FindBestKey Result is " << dch << "/" << dk);
        };

        findBestKey(false);
        bool destHeldBySustain{false};
        if (dch < 0)
        {
            findBestKey(true);
            destHeldBySustain = dch >= 0;
        }

        // auto legato moves a voice still held, and otherwise starts fresh as mono does
        auto autoLegato = isAutoLegato(polyGroup);
        auto autoMoves = autoLegato && anyGatedVoiceIn(polyGroup);
        auto doRetrigger = (ft & static_cast<uint64_t>(MonoPlayModeFeatures::MONO_RETRIGGER)) ||
                           (autoLegato && !autoMoves);
        auto doMove = (ft & static_cast<uint64_t>(MonoPlayModeFeatures::MONO_LEGATO)) || autoMoves;

        if (doRetrigger && dch >= 0 && dk >= 0)
        {
            // Need to know the velocity and the port
            VML("- retrigger Note " << dch << " " << dk << " " << dvel);

            // FIXME
            auto dnid = -1;

            // So now begin end voice transaction
            auto voicesToBeLaunched = vm.responder.beginVoiceCreationTransaction(
                voiceBeginWorkingBuffer, port, dch, dk, dnid, dvel);
            if (voicesToBeLaunched == 0)
            {
                // the held key may no longer map to anything; it stays held in key state
                vm.responder.endVoiceCreationTransaction(port, dch, dk, dnid, dvel);
                return;
            }
            for (int i = 0; i < voicesToBeLaunched; ++i)
            {
                voiceInitInstructionsBuffer[i] = {};
                voiceInitWorkingBuffer[i] = {};
                if (voiceBeginWorkingBuffer[i].polyphonyGroup != polyGroup)
                {
                    voiceInitInstructionsBuffer[i].instruction =
                        VoiceInitInstructionsEntry<Cfg>::Instruction::SKIP;
                }
                else if (contData.has_value())
                {
                    voiceInitInstructionsBuffer[i].continuationData = *contData;
                    voiceInitInstructionsBuffer[i].fromPlayingVoice = true;
                }
            }
            auto voicesLeft = vm.responder.initializeMultipleVoices(
                voicesToBeLaunched, voiceInitInstructionsBuffer, voiceInitWorkingBuffer, port, dch,
                dk, dnid, dvel, 0.f);
            if (voicesLeft <= 0)
            {
                // all skipped or refused, so there is nothing to place
                vm.responder.endVoiceCreationTransaction(port, dch, dk, dnid, dvel);
                return;
            }
            auto idx = 0;
            while (idx < voicesToBeLaunched && !voiceInitWorkingBuffer[idx].voice)
                idx++;

            for (auto &vi : voiceInfo)
            {
                if (idx >= voicesToBeLaunched)
                    break;
                if (!vi.activeVoiceCookie)
                {
                    vi.voiceCounter = mostRecentVoiceCounter++;
                    vi.transactionId = mostRecentTransactionID;
                    vi.port = port;
                    vi.channel = dch;
                    vi.key = dk;
                    vi.noteId = dnid;
                    vi.alreadyStole = false;
                    vi.snapOriginalToCurrent();

                    vi.gated = true;
                    vi.gatedDueToSustain = false;
                    vi.activeVoiceCookie = voiceInitWorkingBuffer[idx].voice;
                    vi.polyGroup = voiceBeginWorkingBuffer[idx].polyphonyGroup;

                    keyStateByPort[vi.port][vi.channel][vi.key][vi.polyGroup] = {vi.transactionId,
                                                                                 dvel};

                    VML("- New Voice assigned with "
                        << mostRecentVoiceCounter << " at pckn=" << port << "/" << dch << "/" << dk
                        << "/" << dnid << " pg=" << vi.polyGroup);

                    adjustSubtreeUsedVoices(vi.polyGroup, 1);
                    ++totalUsedVoices;

                    --voicesLeft;
                    if (voicesLeft == 0)
                    {
                        break;
                    }
                    idx++;
                    while (idx < voicesToBeLaunched && !voiceInitWorkingBuffer[idx].voice)
                        idx++;
                }
            }

            vm.responder.endVoiceCreationTransaction(port, dch, dk, dnid, dvel);
        }

        else if (doMove && dch >= 0 && dk >= 0)
        {
            VML("- Move notes in group " << polyGroup << " to " << dch << "/" << dk);
            for (auto &v : voiceInfo)
            {
                if (v.activeVoiceCookie && v.polyGroup == polyGroup)
                {
                    if (v.gated || v.gatedDueToSustain)
                    {
                        VML("- Move gated voice");
                        vm.responder.moveVoice(v.activeVoiceCookie, port, dch, dk, dvel);
                        v.gatedDueToSustain = destHeldBySustain;
                    }
                    else if (autoLegato)
                    {
                        // released before this phrase, so it keeps releasing where it is
                        continue;
                    }
                    else
                    {
                        VML("- Move and retrigger non gated voice");
                        vm.responder.moveAndRetriggerVoice(v.activeVoiceCookie, port, dch, dk,
                                                           dvel);
                        // The retrigger re-gates the voice, so our record has to say so too or
                        // the note off for dk will skip releasing it. Note on does the same.
                        v.gated = true;
                    }
                    v.port = port;
                    v.channel = dch;
                    v.key = dk;
                }
            }
        }
    }

    bool anyKeyHeldFor(int16_t port, uint64_t polyGroup, int exceptChannel, int exceptKey,
                       bool includeHeldBySustain = false)
    {
        auto &ks = keyStateByPort[port];
        for (int ch = 0; ch < 16; ++ch)
        {
            for (int k = 0; k < 128; ++k)
            {
                auto ksp = ks[ch][k].find(polyGroup);
                if (ksp != ks[ch][k].end() && (includeHeldBySustain || !ksp->second.heldBySustain))
                {
                    if (!(ch == exceptChannel && k == exceptKey))
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    bool isAutoLegato(uint64_t polyGroup) const
    {
        return group(polyGroup).playModeFeatures &
               static_cast<uint64_t>(MonoPlayModeFeatures::MONO_AUTO_LEGATO);
    }

    // note off and release-to-held moves treat auto legato as legato
    bool movesOnRelease(uint64_t polyGroup) const
    {
        return group(polyGroup).playModeFeatures &
               (static_cast<uint64_t>(MonoPlayModeFeatures::MONO_LEGATO) |
                static_cast<uint64_t>(MonoPlayModeFeatures::MONO_AUTO_LEGATO));
    }

    // gated includes held by the sustain pedal
    bool anyGatedVoiceIn(uint64_t polyGroup) const
    {
        for (const auto &v : voiceInfo)
            if (v.activeVoiceCookie && v.polyGroup == polyGroup && v.gated)
                return true;
        return false;
    }

    // pedal up means nothing on its channels is held by sustain any more
    void forgetSustainHeldKeys(int16_t port, int16_t channel)
    {
        auto &ks = keyStateByPort[port];
        for (int ch = 0; ch < 16; ++ch)
        {
            if (channel >= 0 && ch != channel)
                continue;
            for (int k = 0; k < 128; ++k)
            {
                auto &cell = ks[ch][k];
                bool erased{true};
                while (erased)
                {
                    erased = false;
                    for (auto it = cell.begin(); it != cell.end(); ++it)
                    {
                        if (it->second.heldBySustain)
                        {
                            cell.erase(it);
                            erased = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    void debugDumpKeyState(int port) const
    {
        if constexpr (vmLog)
        {
            VML(">>>> Dump Key State " << port);
            auto &ks = keyStateByPort.at(port);
            for (int ch = 0; ch < 16; ++ch)
            {
                for (int k = 0; k < 128; ++k)
                {
                    if (!ks[ch][k].empty())
                    {
                        VML(">>>> - State at " << ch << "/" << k);
                        auto &vmap = ks[ch][k];
                        for (const auto &[pg, it] : vmap)
                        {
                            VML(">>>>   - PG=" << pg);
                            VML(">>>>     " << it.transaction << "/" << it.inceptionVelocity << "/"
                                            << it.heldBySustain);
                        }
                    }
                }
            }
            VML("<<<< Dump Key State");
        }
    }
};

template <typename Cfg, typename Responder, typename MonoResponder>
VoiceManager<Cfg, Responder, MonoResponder>::VoiceManager(Responder &r, MonoResponder &m)
    : responder(r), monoResponder(m), details(*this)
{
    static_assert(constraints::ConstraintsChecker<Cfg, Responder, MonoResponder>::satisfies());
    registerVoiceEndCallback();

    for (auto &c : heldMIDIKeyByChannel)
        for (auto &k : c)
            k = false;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::registerVoiceEndCallback()
{
    responder.setVoiceEndCallback([this](typename Cfg::voice_t *t) { details.endVoice(t); });
}

template <typename Cfg, typename Responder, typename MonoResponder>
bool VoiceManager<Cfg, Responder, MonoResponder>::processNoteOnEvent(
    int16_t port, int16_t channel, int16_t key, int32_t noteid, float velocity,
    float retune) SST_VOICEMANAGER_NONBLOCKING
{
    if (channel >= 0 && channel < 16 && key >= 0 && key < 128)
        heldMIDIKeyByChannel[channel][key] = true;

    // with note ids, each piano group retriggers only the voices of one prior note
    auto &retriggerNoteIdByGroup = details.retriggerNoteIdByGroup;
    retriggerNoteIdByGroup.clear();
    bool didAnyRetrigger{false};

    for (auto &vi : details.voiceInfo)
    {
        if (!vi.matches(port, channel, key, -1)) // dont match noteid
            continue;
        if (details.group(vi.polyGroup).repeatedKeyMode != RepeatedKeyMode::PIANO)
            continue;

        /*
         * This condition allows voice stacks to occur. See the
         * 'Stacked Voices' piano mode note id test for instance
         */
        if (vi.gated && !vi.gatedDueToSustain)
            continue;

        // -1 means the group has retriggered but not yet locked onto a note id
        auto lock = retriggerNoteIdByGroup.find(vi.polyGroup);
        if (vi.noteId != -1 && noteid != -1)
        {
            if (lock == retriggerNoteIdByGroup.end() || lock->second == -1)
            {
                retriggerNoteIdByGroup[vi.polyGroup] = vi.noteId;
            }
            else if (vi.noteId != lock->second)
            {
                // a different stacked note on this key; leave it releasing
                continue;
            }
        }
        else if (lock == retriggerNoteIdByGroup.end())
        {
            retriggerNoteIdByGroup[vi.polyGroup] = -1;
        }

        if (!didAnyRetrigger)
            ++details.mostRecentTransactionID;

        if (vi.voiceId > 0)
            responder.discardHostVoice(vi.voiceId);

        responder.retriggerVoiceWithNewNoteID(vi.activeVoiceCookie, noteid, velocity);
        vi.gated = true;
        // We are not gated because of sustain; we are gated because we are gated.
        // If we release we will turn gatedDueToSustain back on
        vi.gatedDueToSustain = false;
        vi.voiceCounter = ++details.mostRecentVoiceCounter;
        vi.transactionId = details.mostRecentTransactionID;
        vi.noteIdStack[vi.noteIdStackPos] = noteid;
        vi.noteIdStackPos = (vi.noteIdStackPos + 1) & (Details::VoiceInfo::noteIdStackSize - 1);

        vi.noteId = noteid;
        vi.voiceId = noteid;
        vi.alreadyStole = false;

        didAnyRetrigger = true;
    }

    VML("- About to call beginVoiceCreationTransaction");
    auto voicesToBeLaunched = responder.beginVoiceCreationTransaction(
        details.voiceBeginWorkingBuffer, port, channel, key, noteid, velocity);
    VML("- Post begin transaction: voicesToBeLaunched=" << voicesToBeLaunched << " voices");

    if (voicesToBeLaunched == 0)
    {
        responder.endVoiceCreationTransaction(port, channel, key, noteid, velocity);
        return true;
    }

    auto isRetriggeredGroup = [&](uint64_t g)
    { return retriggerNoteIdByGroup.find(g) != retriggerNoteIdByGroup.end(); };

    if (didAnyRetrigger)
    {
        bool anyToLaunch{false};
        for (int i = 0; i < voicesToBeLaunched; ++i)
            anyToLaunch = anyToLaunch ||
                          !isRetriggeredGroup(details.voiceBeginWorkingBuffer[i].polyphonyGroup);

        if (!anyToLaunch)
        {
            responder.endVoiceCreationTransaction(port, channel, key, noteid, velocity);
            return true;
        }
    }

    auto &createdByPolyGroup = details.createdByPolyGroup;
    auto &monoGroups = details.monoGroups;
    createdByPolyGroup.clear();
    monoGroups.clear();
    for (int i = 0; i < voicesToBeLaunched; ++i)
    {
        auto polyGroup = details.voiceBeginWorkingBuffer[i].polyphonyGroup;
        assert(details.groups.find(polyGroup) != details.groups.end());

        if (isRetriggeredGroup(polyGroup))
            continue;

        ++createdByPolyGroup[polyGroup];
        if (details.group(polyGroup).playMode == PlayMode::MONO_NOTES)
        {
            monoGroups.insert(polyGroup);
        }
    }

    // MONO_PER_KEY groups end whatever they have sounding on this key, held or not, so
    // the new strike starts fresh voices.
    for (const auto &kv : createdByPolyGroup)
    {
        auto polyGroup = kv.first;
        const auto &gs = details.group(polyGroup);
        if (gs.playMode != PlayMode::POLY_VOICES ||
            gs.repeatedKeyMode != RepeatedKeyMode::MONO_PER_KEY)
            continue;

        for (auto &vi : details.voiceInfo)
        {
            if (!vi.activeVoiceCookie || vi.alreadyStole || vi.polyGroup != polyGroup ||
                vi.port != port || vi.channel != channel || vi.key != key)
                continue;

            VML("- Mono per key ending " << vi.activeVoiceCookie << " in " << polyGroup);
            responder.terminateVoice(vi.activeVoiceCookie);
            // a deferred end stays marked so the steal below counts it as freed
            if (vi.activeVoiceCookie)
                vi.alreadyStole = true;
        }
    }

    VML("======== LAUNCHING " << voicesToBeLaunched << " @ " << port << "/" << channel << "/" << key
                              << "/" << noteid << " ============");

    for (int i = 0; i < voicesToBeLaunched; ++i)
    {
        details.voiceInitInstructionsBuffer[i] = {};
        const auto &vbb = details.voiceBeginWorkingBuffer[i];
        auto polyGroup = vbb.polyphonyGroup;
        assert(details.groups.find(polyGroup) != details.groups.end());

        if (isRetriggeredGroup(polyGroup))
        {
            details.voiceInitInstructionsBuffer[i].instruction =
                VoiceInitInstructionsEntry<Cfg>::Instruction::SKIP;
            continue;
        }

        auto pm = details.group(polyGroup).playMode;
        if (pm == PlayMode::MONO_NOTES)
            continue;

        VML("Poly Stealing:");
        VML("- Voice " << i << " group=" << polyGroup << " mode=" << static_cast<int>(pm));
        VML("- Checking polygroup " << polyGroup);

        // voices already ending in this group still count as used until they call back
        int32_t pendingEnd{0};
        for (const auto &vi : details.voiceInfo)
            if (vi.activeVoiceCookie && vi.alreadyStole && vi.polyGroup == polyGroup)
                ++pendingEnd;

        // Free voices is the min over polyGroup's whole ancestor chain and the global
        // pool. The steal scope is the deepest full level on that chain (the global pool
        // is the topmost level): a voice in its subtree decrements it and every shallower
        // full ancestor at once, while a leaf below it is left free to grow.
        int32_t globalFreeVoices = Cfg::maxVoiceCount - details.totalUsedVoices + pendingEnd;
        int32_t voicesFree = globalFreeVoices;
        uint64_t stealScope{polyGroup};
        bool stealGlobal{false};
        bool foundFull{false};
        for (uint64_t g = polyGroup; g != noPolyphonyGroupParent; g = details.group(g).parentGroup)
        {
            // Raw free can go negative under delayed termination (usedVoices outruns the
            // limit until the end callback fires); clamp for the budget min but keep the
            // raw sign to detect a full level.
            int32_t gFreeRaw =
                details.group(g).polyLimit - details.group(g).usedVoices + pendingEnd;
            voicesFree = std::min(voicesFree, std::max(0, gFreeRaw));
            if (gFreeRaw <= 0 && !foundFull)
            {
                stealScope = g;
                foundFull = true;
            }
        }
        if (!foundFull && globalFreeVoices <= 0)
            stealGlobal = true;

        VML("- VoicesFree=" << voicesFree << " toBeCreated=" << createdByPolyGroup.at(polyGroup)
                            << " stealScope=" << stealScope << " stealGlobal=" << stealGlobal
                            << " globalFreeVoices=" << globalFreeVoices);

        auto voicesToSteal = std::max(createdByPolyGroup.at(polyGroup) - voicesFree, 0);

        VML("- Voices to steal is " << voicesToSteal);
        auto lastVoicesToSteal = voicesToSteal + 1;
        while (voicesToSteal > 0 && voicesToSteal != lastVoicesToSteal)
        {
            lastVoicesToSteal = voicesToSteal;
            // Priority mode is the triggering leaf's, even when the steal scope is an
            // ancestor (decision #1); we may switch to group(stealScope)'s mode later.
            auto stealVoiceIndex = details.findNextStealableVoiceInfo(
                stealScope, details.group(polyGroup).stealingPriorityMode, stealGlobal);
            VML("- " << voicesToSteal << " from " << stealScope << " stealing voice "
                     << stealVoiceIndex);
            if (stealVoiceIndex >= 0)
            {
                auto &stealVoice = details.voiceInfo[stealVoiceIndex];
                responder.terminateVoice(stealVoice.activeVoiceCookie);
                VML("  - SkipThis found");
                --voicesToSteal;

                /*
                 * This code makes sure if voices were launched from the same
                 * event they are reaped together
                 */
                for (const auto &v : details.voiceInfo)
                {
                    if (v.activeVoiceCookie &&
                        v.activeVoiceCookie != stealVoice.activeVoiceCookie &&
                        v.transactionId == stealVoice.transactionId)
                    {
                        responder.terminateVoice(v.activeVoiceCookie);
                        --voicesToSteal;
                    }
                }
            }
        }
    }

    // Mono Stealing
    if (!monoGroups.empty())
        VML("Mono Stealing:");
    for (const auto &mpg : monoGroups)
    {
        VML("- Would steal all voices in " << mpg);
        auto autoLegato = details.isAutoLegato(mpg);
        // auto legato is legato while a key or the pedal holds the voice, mono otherwise
        bool isLegato = (details.group(mpg).playModeFeatures &
                         static_cast<uint64_t>(MonoPlayModeFeatures::MONO_LEGATO)) ||
                        (autoLegato && details.anyGatedVoiceIn(mpg));
        VML("- IsLegato : " << isLegato);
        if (isLegato)
        {
            bool foundOne{false};
            for (auto &v : details.voiceInfo)
            {
                if (v.activeVoiceCookie && v.polyGroup == mpg)
                {
                    // a voice released before this phrase keeps releasing where it is
                    if (autoLegato && !v.gated)
                        continue;

                    VML("  - Moving existing voice " << &v << " " << v.activeVoiceCookie << " to "
                                                     << key << " (" << v.gated << ")");

                    // Check if the new note wins under the mono priority mode.
                    // LATEST always wins (default). HIGHEST only wins if the new key is
                    // higher than the currently playing key; LOWEST only wins if lower.
                    // If the existing voice is no longer gated (releasing), it cannot
                    // block the new note regardless of priority mode.
                    auto mpm = details.group(mpg).monoPriorityMode;
                    bool newNoteWins = true;
                    if (v.gated)
                    {
                        if (mpm == MonoPriorityMode::HIGHEST)
                            newNoteWins = (key >= v.key);
                        else if (mpm == MonoPriorityMode::LOWEST)
                            newNoteWins = (key <= v.key);
                    }

                    if (newNoteWins)
                    {
                        if (v.gated)
                        {
                            responder.moveVoice(v.activeVoiceCookie, port, channel, key, velocity);
                        }
                        else
                        {
                            responder.moveAndRetriggerVoice(v.activeVoiceCookie, port, channel, key,
                                                            velocity);
                        }

                        v.noteIdStack[v.noteIdStackPos] = noteid;
                        v.noteIdStackPos =
                            (v.noteIdStackPos + 1) & (Details::VoiceInfo::noteIdStackSize - 1);
                        v.noteId = noteid;
                        v.port = port;
                        v.channel = channel;
                        v.key = key;
                        v.gated = true;
                        v.gatedDueToSustain = false;
                    }

                    // Whether or not the voice moved, no new voice is created for this note.
                    responder.discardHostVoice(noteid);
                    foundOne = true;
                }
            }
            if (foundOne)
            {
                for (int i = 0; i < voicesToBeLaunched; ++i)
                {
                    if (details.voiceBeginWorkingBuffer[i].polyphonyGroup == mpg)
                    {
                        VML("  - Setting instruction " << i << " to skip " << mpg);
                        details.voiceInitInstructionsBuffer[i].instruction =
                            VoiceInitInstructionsEntry<Cfg>::Instruction::SKIP;
                    }
                }
            }
        }
        else
        {
            // Check stealing priority against the first active voice found (all mono voices
            // for a group share the same key, so comparing once is sufficient).
            // If the existing voice is no longer gated (releasing), it cannot block the
            // new note regardless of priority mode.
            bool checkedPriority{false};
            bool newNoteWins{true};

            // Layered zones give a mono group several voices on one key and several
            // launch entries, so pair them off rather than tagging entry zero each time
            int contIdx{0};
            int lastContEntry{-1};
            auto nextContEntry = [this, &contIdx, voicesToBeLaunched, mpg]() -> int
            {
                while (contIdx < voicesToBeLaunched &&
                       details.voiceBeginWorkingBuffer[contIdx].polyphonyGroup != mpg)
                    contIdx++;
                return contIdx < voicesToBeLaunched ? contIdx++ : -1;
            };

            for (const auto &v : details.voiceInfo)
            {
                if (v.activeVoiceCookie && v.polyGroup == mpg)
                {
                    if (!checkedPriority)
                    {
                        if (v.gated)
                        {
                            auto mpm = details.group(mpg).monoPriorityMode;
                            if (mpm == MonoPriorityMode::HIGHEST)
                                newNoteWins = (key >= v.key);
                            else if (mpm == MonoPriorityMode::LOWEST)
                                newNoteWins = (key <= v.key);
                        }
                        checkedPriority = true;
                    }

                    if (newNoteWins)
                    {
                        VML("- Stealing voice " << v.key);
                        auto i = nextContEntry();
                        if (i >= 0)
                        {
                            if constexpr (HasVoiceContinuationData<Cfg>)
                            {
                                details.voiceInitInstructionsBuffer[i].continuationData =
                                    responder.getContinuationData(v.activeVoiceCookie);
                            }
                            else
                            {
                                details.voiceInitInstructionsBuffer[i].continuationData = v.key;
                            }
                            details.voiceInitInstructionsBuffer[i].fromPlayingVoice = true;
                            lastContEntry = i;
                        }
                        responder.terminateVoice(v.activeVoiceCookie);
                    }
                }
            }

            // more new voices than stolen ones; they all continue from the last donor
            if (lastContEntry >= 0)
            {
                for (auto i = nextContEntry(); i >= 0; i = nextContEntry())
                {
                    details.voiceInitInstructionsBuffer[i].continuationData =
                        details.voiceInitInstructionsBuffer[lastContEntry].continuationData;
                    details.voiceInitInstructionsBuffer[i].fromPlayingVoice = true;
                }
            }

            if (checkedPriority && !newNoteWins)
            {
                // New note doesn't win — keep the existing voice and skip new voice creation.
                for (int i = 0; i < voicesToBeLaunched; ++i)
                {
                    if (details.voiceBeginWorkingBuffer[i].polyphonyGroup == mpg)
                    {
                        details.voiceInitInstructionsBuffer[i].instruction =
                            VoiceInitInstructionsEntry<Cfg>::Instruction::SKIP;
                    }
                }
                responder.discardHostVoice(noteid);
            }
        }
    }

    if (details.lastPBByChannel[channel] != 0)
    {
        monoResponder.setMIDIPitchBend(channel, details.lastPBByChannel[channel] + 8192);
    }

    int cid{0};
    for (auto &mcc : details.midiCCCache[channel])
    {
        if (mcc != 0)
        {
            monoResponder.setMIDI1CC(channel, cid, mcc);
        }
        cid++;
    }

    if constexpr (vmLog)
    {
        VML("- Instruction Buffer (size " << voicesToBeLaunched << ")");
        for (int i = 0; i < voicesToBeLaunched; ++i)
        {
            VML("  - i=" << i << " inst="
                         << static_cast<int>(details.voiceInitInstructionsBuffer[i].instruction)
                         << " pg=" << details.voiceBeginWorkingBuffer[i].polyphonyGroup);
        }
    }
    auto voicesLaunched = responder.initializeMultipleVoices(
        voicesToBeLaunched, details.voiceInitInstructionsBuffer, details.voiceInitWorkingBuffer,
        port, channel, key, noteid, velocity, retune);

    VML("- Voices created " << voicesLaunched);
    details.debugDumpKeyState(port);

    if (voicesLaunched != voicesToBeLaunched)
    {
        // This is probably OK
    }

    ++details.mostRecentTransactionID;
    if (voicesLaunched == 0)
    {
        for (int i = 0; i < voicesToBeLaunched; ++i)
        {
            // bail but still record the key press
            details.keyStateByPort[port][channel][key]
                                  [details.voiceBeginWorkingBuffer[i].polyphonyGroup] = {
                details.mostRecentTransactionID, velocity};
        }

        responder.endVoiceCreationTransaction(port, channel, key, noteid, velocity);

        return didAnyRetrigger;
    }

    auto voicesLeft = voicesLaunched;
    VML("- VoicesToBeLaunced " << voicesToBeLaunched << " voices launched " << voicesLaunched);

    auto placeVoiceFromIndex = [&](int index)
    {
        for (auto &vi : details.voiceInfo)
        {
            if (!vi.activeVoiceCookie)
            {
                vi.voiceCounter = details.mostRecentVoiceCounter++;
                vi.transactionId = details.mostRecentTransactionID;
                vi.port = port;
                vi.channel = channel;
                vi.key = key;
                vi.noteId = noteid;
                vi.snapOriginalToCurrent();

                vi.gated = true;
                vi.gatedDueToSustain = false;
                vi.activeVoiceCookie = details.voiceInitWorkingBuffer[index].voice;
                vi.polyGroup = details.voiceBeginWorkingBuffer[index].polyphonyGroup;
                vi.noteIdStackPos = 1;
                vi.noteIdStack[0] = noteid;
                vi.voiceId = noteid;
                vi.alreadyStole = false;

                VML("- New Voice assigned from "
                    << index << " with " << details.mostRecentVoiceCounter << " at pckn=" << port
                    << "/" << channel << "/" << key << "/" << noteid << " pg=" << vi.polyGroup
                    << " avc=" << vi.activeVoiceCookie);

                assert(details.groups.find(vi.polyGroup) != details.groups.end());
                details.adjustSubtreeUsedVoices(vi.polyGroup, 1);
                ++details.totalUsedVoices;
                return true;
            }
        }
        return false;
    };

    for (int i = 0; i < voicesToBeLaunched; ++i)
    {
        details.keyStateByPort[port][channel][key]
                              [details.voiceBeginWorkingBuffer[i].polyphonyGroup] = {
            details.mostRecentTransactionID, velocity};

        if (details.voiceInitInstructionsBuffer[i].instruction !=
                VoiceInitInstructionsEntry<Cfg>::Instruction::SKIP &&
            details.voiceInitWorkingBuffer[i].voice)
        {
            placeVoiceFromIndex(i);
            --voicesLeft;
        }
    }

    // assert(voicesLeft == 0);

    responder.endVoiceCreationTransaction(port, channel, key, noteid, velocity);

    return didAnyRetrigger;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::processNoteOffEvent(
    int16_t port, int16_t channel, int16_t key, int32_t noteid,
    float velocity) SST_VOICEMANAGER_NONBLOCKING
{
    // key and sustain state is indexed by port/channel/key, so release each concrete match
    if (port < 0 || channel < 0 || key < 0)
    {
        auto &targets = details.wildcardOffTargets;
        targets.clear();
        for (auto &vi : details.voiceInfo)
        {
            if (vi.matches(port, channel, key, noteid) && vi.port >= 0 && vi.channel >= 0 &&
                vi.channel < 16 && vi.key >= 0 && vi.key < 128)
            {
                targets.insert(((uint64_t)(uint16_t)vi.port << 32) |
                               ((uint64_t)(uint16_t)vi.channel << 16) | (uint16_t)vi.key);
            }
        }
        for (auto t : targets)
        {
            processNoteOffEvent((int16_t)(t >> 32), (int16_t)((t >> 16) & 0xFFFF),
                                (int16_t)(t & 0xFFFF), noteid, velocity);
        }
        return;
    }

    if (channel >= 0 && channel < 16 && key >= 0 && key < 128)
        heldMIDIKeyByChannel[channel][key] = false;

    auto &retriggerGroups = details.retriggerGroups;
    retriggerGroups.clear();

    VML("==== PROCESS NOTE OFF " << port << "/" << channel << "/" << key << "/" << noteid << " @ "
                                 << velocity);
    for (auto &vi : details.voiceInfo)
    {
        if (vi.matches(port, channel, key, noteid))
        {
            VML("- Found matching release note at " << vi.polyGroup << " " << vi.key << " "
                                                    << vi.gated);
            if (details.group(vi.polyGroup).playMode == PlayMode::MONO_NOTES)
            {
                if (details.movesOnRelease(vi.polyGroup))
                {
                    bool anyOtherOption = details.anyKeyHeldFor(port, vi.polyGroup, channel, key);
                    VML("- AnoyOther check for legato at "
                        << vi.polyGroup << " " << static_cast<int>(channel) << " "
                        << static_cast<int>(key) << " is " << anyOtherOption);
                    if (anyOtherOption)
                    {
                        if constexpr (HasVoiceContinuationData<Cfg>)
                            retriggerGroups[vi.polyGroup] =
                                responder.getContinuationData(vi.activeVoiceCookie);
                        else
                            retriggerGroups[vi.polyGroup] = std::nullopt;
                        VML("- A key is down in same group. Initiating mono legato move");
                        continue;
                    }
                    else
                    {
                        auto &ks = details.keyStateByPort[port];
                        for (int ch = 0; ch < 16; ++ch)
                        {
                            for (int k = 0; k < 128; ++k)
                            {
                                for (const auto &[g, s] : ks[ch][k])
                                {
                                    VML("=== Held Key " << g << " " << s.transaction
                                                        << " at k=" << (int)k << " ch=" << (int)ch)
                                }
                            }
                        }
                    }
                }
                auto susCh = dialect == MIDI1Dialect::MIDI1_MPE ? mpeGlobalChannel : channel;
                if (details.sustainOn[susCh])
                {
                    VML("- Release with sustain on. Checking to see if there are gated voices "
                        "away");

                    details.debugDumpKeyState(port);
                    if (details.anyKeyHeldFor(port, vi.polyGroup, channel, key))
                    {
                        VML("- There's a gated key away so untrigger this");
                        if constexpr (HasVoiceContinuationData<Cfg>)
                            retriggerGroups[vi.polyGroup] =
                                responder.getContinuationData(vi.activeVoiceCookie);
                        else
                            retriggerGroups[vi.polyGroup] = std::nullopt;
                        responder.terminateVoice(vi.activeVoiceCookie);
                        VML("- Gated to False ***");
                        vi.gated = false;
                    }
                    else
                    {
                        vi.gatedDueToSustain = true;
                    }
                }
                else
                {
                    if (vi.gated)
                    {
                        bool anyOtherOption =
                            details.anyKeyHeldFor(port, vi.polyGroup, channel, key);
                        if (anyOtherOption)
                        {
                            VML("- Hard Terminate voice with other away " << vi.polyGroup << " "
                                                                          << vi.activeVoiceCookie);
                            if constexpr (HasVoiceContinuationData<Cfg>)
                                retriggerGroups[vi.polyGroup] =
                                    responder.getContinuationData(vi.activeVoiceCookie);
                            else
                                retriggerGroups[vi.polyGroup] = std::nullopt;
                            responder.terminateVoice(vi.activeVoiceCookie);
                        }
                        else
                        {
                            VML("- Release voice completely (no other)" << vi.polyGroup << " "
                                                                        << vi.activeVoiceCookie);
                            responder.releaseVoice(vi.activeVoiceCookie, velocity);
                        }
                        VML("- Gated to False ***");
                        vi.gated = false;
                    }
                }
            }
            else
            {
                // Poly branch ere
                auto susCh = dialect == MIDI1Dialect::MIDI1_MPE ? mpeGlobalChannel : channel;
                if (details.sustainOn[susCh])
                {
                    vi.gatedDueToSustain = true;
                }
                else
                {
                    if (vi.gated)
                    {
                        responder.releaseVoice(vi.activeVoiceCookie, velocity);
                        VML("- Gated to False ***");
                        vi.gated = false;
                    }
                }
            }
        }
    }

    auto susCh = dialect == MIDI1Dialect::MIDI1_MPE ? mpeGlobalChannel : channel;
    if (details.sustainOn[susCh])
    {
        VML("- Updating just-by-sustain at " << port << " " << channel << " " << key);
        for (auto &inf : details.keyStateByPort[port][channel][key])
        {
            inf.second.heldBySustain = true;
        }
    }
    else
    {
        VML("-  Clearing keyStateByPort at " << port << " " << channel << " " << key);
        details.keyStateByPort[port][channel][key].clear();
    }

    details.debugDumpKeyState(port);

    for (const auto &[rtg, contData] : retriggerGroups)
    {
        VML("- Retriggering mono group " << rtg);
        details.doMonoRetrigger(port, rtg, contData);
        if (noteid >= 0)
        {
            for (auto &vi : details.voiceInfo)
            {
                if (vi.polyGroup == rtg && vi.activeVoiceCookie)
                {
                    vi.removeNoteIdFromStack(noteid);
                }
            }
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::updateSustainPedal(
    int16_t port, int16_t channel, int8_t level) SST_VOICEMANAGER_NONBLOCKING
{
    auto sop = details.sustainOn[channel];
    details.sustainOn[channel] = level > 64;
    if (sop != details.sustainOn[channel])
    {
        if (!details.sustainOn[channel])
        {
            VML("Sustain Release");
            auto channelMatch = dialect == MIDI1Dialect::MIDI1_MPE ? -1 : channel;
            auto &retriggerGroups = details.sustainRetriggerGroups;
            retriggerGroups.clear();
            // release all voices with sustain gates
            for (auto &vi : details.voiceInfo)
            {
                if (!vi.activeVoiceCookie)
                    continue;

                VML("- Checking " << vi.gated << " " << vi.gatedDueToSustain << " " << vi.key);
                if (vi.gatedDueToSustain && vi.matches(port, channelMatch, -1, -1))
                {
                    details.keyStateByPort[vi.port][vi.channel][vi.key].clear();

                    if (details.group(vi.polyGroup).playMode == PlayMode::MONO_NOTES)
                    {
                        retriggerGroups.insert(vi.polyGroup);

                        // a key still down keeps an auto legato phrase going, so it moves there
                        if (details.isAutoLegato(vi.polyGroup) &&
                            details.anyKeyHeldFor(vi.port, vi.polyGroup, -1, -1))
                        {
                            vi.gatedDueToSustain = false;
                            continue;
                        }
                    }
                    responder.releaseVoice(vi.activeVoiceCookie, 0);

                    VML("- Gated to False ***");
                    vi.gated = false;
                    vi.gatedDueToSustain = false;
                }
            }

            details.forgetSustainHeldKeys(port, channelMatch);

            for (const auto &rtg : retriggerGroups)
            {
                details.doMonoRetrigger(port, rtg);
            }
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routeMIDIPitchBend(
    int16_t port, int16_t channel, int16_t pb14bit) SST_VOICEMANAGER_NONBLOCKING
{
    if (dialect == MIDI1Dialect::MIDI1)
    {
        details.doMonoPitchBend(port, channel, pb14bit);
    }
    else if (dialect == MIDI1Dialect::MIDI1_MPE)
    {
        if (channel == mpeGlobalChannel)
        {
            details.doMonoPitchBend(port, -1, pb14bit);
        }
        else
        {
            details.doMPEPitchBend(port, channel, pb14bit);
        }
    }
    else
    {
        // Code this dialect! What is it even?
        assert(false);
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
size_t
VoiceManager<Cfg, Responder, MonoResponder>::getVoiceCount() const SST_VOICEMANAGER_NONBLOCKING
{
    size_t res{0};
    for (const auto &vi : details.voiceInfo)
    {
        res += (vi.activeVoiceCookie != nullptr);
    }
    return res;
}

template <typename Cfg, typename Responder, typename MonoResponder>
size_t
VoiceManager<Cfg, Responder, MonoResponder>::getGatedVoiceCount() const SST_VOICEMANAGER_NONBLOCKING
{
    size_t res{0};
    for (const auto &vi : details.voiceInfo)
    {
        res += (vi.activeVoiceCookie != nullptr && vi.gated) ? 1 : 0;
    }
    return res;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routeNoteExpression(
    int16_t port, int16_t channel, int16_t key, int32_t noteid, int32_t expression,
    double value) SST_VOICEMANAGER_NONBLOCKING
{
    for (auto &vi : details.voiceInfo)
    {
        if (vi.matches(port, channel, key,
                       noteid)) // all keys and notes on a channel for midi PB
        {
            responder.setNoteExpression(vi.activeVoiceCookie, expression, value);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routePolyphonicParameterModulation(
    int16_t port, int16_t channel, int16_t key, int32_t voiceid, uint32_t parameter,
    double value) SST_VOICEMANAGER_NONBLOCKING
{
    for (auto &vi : details.voiceInfo)
    {
        if (vi.matchesVoiceId(voiceid))
        {
            responder.setVoicePolyphonicParameterModulation(vi.activeVoiceCookie, parameter, value);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routeMonophonicParameterModulation(
    int16_t port, int16_t channel, int16_t key, uint32_t parameter,
    double value) SST_VOICEMANAGER_NONBLOCKING
{
    for (auto &vi : details.voiceInfo)
    {
        if (vi.activeVoiceCookie)
        {
            responder.setVoiceMonophonicParameterModulation(vi.activeVoiceCookie, parameter, value);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routePolyphonicAftertouch(
    int16_t port, int16_t channel, int16_t key, int8_t pat) SST_VOICEMANAGER_NONBLOCKING
{
    for (auto &vi : details.voiceInfo)
    {
        if (vi.matches(port, channel, key, -1)) // all keys and notes on a channel for midi PB
        {
            responder.setPolyphonicAftertouch(vi.activeVoiceCookie, pat);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routeChannelPressure(
    int16_t port, int16_t channel, int8_t pat) SST_VOICEMANAGER_NONBLOCKING
{
    if (dialect == MIDI1Dialect::MIDI1)
    {
        details.doMonoChannelPressure(port, channel, pat);
    }
    else if (dialect == MIDI1Dialect::MIDI1_MPE)
    {
        if (channel == mpeGlobalChannel)
        {
            details.doMonoChannelPressure(port, channel, pat);
        }
        else
        {
            details.doMPEChannelPressure(port, channel, pat);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::routeMIDI1CC(
    int16_t port, int16_t channel, int8_t cc, int8_t val) SST_VOICEMANAGER_NONBLOCKING
{
    if (dialect == MIDI1Dialect::MIDI1_MPE && channel != mpeGlobalChannel && cc == mpeTimbreCC)
    {
        for (auto &vi : details.voiceInfo)
        {
            if (vi.activeVoiceCookie && vi.port == port && vi.channel == channel && vi.gated)
            {
                responder.setVoiceMIDIMPETimbre(vi.activeVoiceCookie, val);
            }
        }
    }
    else
    {
        details.midiCCCache[channel][cc] = val;
        monoResponder.setMIDI1CC(channel, cc, val);
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::allSoundsOff() SST_VOICEMANAGER_NONBLOCKING
{
    for (const auto &v : details.voiceInfo)
    {
        if (v.activeVoiceCookie)
        {
            responder.terminateVoice(v.activeVoiceCookie);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::allSoundsOffMatching(
    std::function<bool(typename Cfg::voice_t *)> pred) SST_VOICEMANAGER_NONBLOCKING
{
    for (const auto &v : details.voiceInfo)
    {
        if (v.activeVoiceCookie && pred(v.activeVoiceCookie))
        {
            responder.terminateVoice(v.activeVoiceCookie);
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::allNotesOff() SST_VOICEMANAGER_NONBLOCKING
{
    for (auto &v : details.voiceInfo)
    {
        if (v.activeVoiceCookie)
        {
            responder.releaseVoice(v.activeVoiceCookie, 0);
            VML("- Gated to False ***");
            v.gated = false;
        }
    }
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::setPolyphonyGroupVoiceLimit(uint64_t groupId,
                                                                              int32_t limit)
{
    details.guaranteeGroup(groupId);
    // A limit below 1 or above the physical pool is meaningless; clamp rather than reject
    auto newLimit = std::clamp(limit, 1, static_cast<int32_t>(Cfg::maxVoiceCount));
    details.group(groupId).polyLimit = newLimit;

    // Lowering the limit below the group's current active count steals the excess now
    // rather than waiting for the next note-on to enforce it.
    auto excess = details.group(groupId).usedVoices - newLimit;
    if (excess > 0)
        details.stealVoicesFromGroup(groupId, excess);
}

template <typename Cfg, typename Responder, typename MonoResponder>
int32_t VoiceManager<Cfg, Responder, MonoResponder>::getPolyphonyGroupVoiceLimit(
    uint64_t groupId) const SST_VOICEMANAGER_NONBLOCKING
{
    auto it = details.groups.find(groupId);
    if (it == details.groups.end())
        return static_cast<int32_t>(Cfg::maxVoiceCount);
    return it->second.polyLimit;
}

template <typename Cfg, typename Responder, typename MonoResponder>
bool VoiceManager<Cfg, Responder, MonoResponder>::setPolyphonyGroupParent(uint64_t childGroup,
                                                                          uint64_t parentGroupId)
{
    details.guaranteeGroup(childGroup);

    if (parentGroupId == noPolyphonyGroupParent)
    {
        details.group(childGroup).parentGroup = noPolyphonyGroupParent;
        details.recomputeUsedVoices();
        return true;
    }

    details.guaranteeGroup(parentGroupId);

    // Reject a cycle: parentGroupId may not already sit in childGroup's subtree
    // (childGroup == parentGroupId is the self-parent case and is caught here too).
    if (details.isDescendantOrSelf(parentGroupId, childGroup))
        return false;

    // Only leaf groups may be MONO; a parent must be POLY.
    if (details.group(parentGroupId).playMode != PlayMode::POLY_VOICES)
        return false;

    details.group(childGroup).parentGroup = parentGroupId;
    details.recomputeUsedVoices();
    return true;
}

template <typename Cfg, typename Responder, typename MonoResponder>
bool VoiceManager<Cfg, Responder, MonoResponder>::setPlaymode(uint64_t groupId, PlayMode pm,
                                                              uint64_t features)
{
    details.guaranteeGroup(groupId);

    // Only leaf groups may be MONO; a group with children must stay POLY so the mono
    // machinery (which keys on a voice's exact leaf group) never silently no-ops.
    if (pm != PlayMode::POLY_VOICES && details.hasChildren(groupId))
        return false;

    // Changing the play mode or features of a group while voices are sounding leaves
    // those voices in a mode they were not started under. Rather than try to reconcile,
    // hard-terminate every voice in the group (an allSoundsOff scoped to the group) and
    // clear its held-key state so a later note-off cannot resurrect a voice from it.
    bool modeChanged = details.group(groupId).playMode != pm ||
                       details.group(groupId).playModeFeatures != features;
    if (modeChanged)
    {
        for (const auto &vi : details.voiceInfo)
        {
            if (vi.activeVoiceCookie && vi.polyGroup == groupId)
            {
                responder.terminateVoice(vi.activeVoiceCookie);
            }
        }
        for (auto &[p, ks] : details.keyStateByPort)
        {
            for (auto &chState : ks)
                for (auto &keyState : chState)
                    keyState.erase(groupId);
        }
    }

    details.group(groupId).playMode = pm;
    details.group(groupId).playModeFeatures = features;
    return true;
}

template <typename Cfg, typename Responder, typename MonoResponder>
typename VoiceManager<Cfg, Responder, MonoResponder>::PlayMode
VoiceManager<Cfg, Responder, MonoResponder>::getPlaymode(uint64_t groupId) const
    SST_VOICEMANAGER_NONBLOCKING
{
    auto it = details.groups.find(groupId);
    if (it == details.groups.end())
        return PlayMode::POLY_VOICES;
    return it->second.playMode;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::setStealingPriorityMode(uint64_t groupId,
                                                                          StealingPriorityMode pm)
{
    details.guaranteeGroup(groupId);
    details.group(groupId).stealingPriorityMode = pm;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::setMonoPriorityMode(uint64_t groupId,
                                                                      MonoPriorityMode pm)
{
    details.guaranteeGroup(groupId);
    details.group(groupId).monoPriorityMode = pm;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::setRepeatedKeyMode(uint64_t groupId,
                                                                     RepeatedKeyMode rkm)
{
    details.guaranteeGroup(groupId);
    details.group(groupId).repeatedKeyMode = rkm;
}

template <typename Cfg, typename Responder, typename MonoResponder>
typename VoiceManager<Cfg, Responder, MonoResponder>::RepeatedKeyMode
VoiceManager<Cfg, Responder, MonoResponder>::getRepeatedKeyMode(uint64_t groupId) const
    SST_VOICEMANAGER_NONBLOCKING
{
    auto it = details.groups.find(groupId);
    if (it == details.groups.end())
        return RepeatedKeyMode::MULTI_VOICE;
    return it->second.repeatedKeyMode;
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::guaranteeGroup(uint64_t groupId)
{
    details.guaranteeGroup(groupId);
}

template <typename Cfg, typename Responder, typename MonoResponder>
void VoiceManager<Cfg, Responder, MonoResponder>::guaranteePort(int16_t port)
{
    details.guaranteePort(port);
}
} // namespace sst::voicemanager
#endif // INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_IMPL_H
