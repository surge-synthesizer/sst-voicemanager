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

#ifndef INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_H
#define INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_H

#include <array>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <algorithm>
#include <functional>

#include <sst/cpputils/rtsan_support.h>

// Tags the audio-thread API points as a realtime, non-throwing context. The `noexcept` is
// unconditional (it is the realtime contract and clang requires it of a nonblocking function,
// so the signature stays consistent across builds); the [[clang::nonblocking]] checking only
// engages under a realtime-sanitizer build and is a no-op on every other compiler.
#define SST_VOICEMANAGER_NONBLOCKING noexcept SST_CPPUTILS_NONBLOCKING

/**
 * \mainpage SST Voice Manager
 *
 * The SST Voice Manager abstracts the concept of voice management into a header-only class
 * which collaborates with your synth using 'responders', or objects which can undertake
 * activities around a single voice or single monophonic value.
 */

namespace sst::voicemanager
{

/**
 * HasVoiceContinuationData is a concept which checks if the Cfg type has a
 * continuationData_t typedef
 */
template <typename Cfg>
concept HasVoiceContinuationData = requires { typename Cfg::continuationData_t; };

/**
 * VoiceInitBufferEntry is the object which the responder needs to populate
 * in the voice initiation creation lifecycle.
 *
 * @tparam Cfg the voice manager configuration trait
 */
template <typename Cfg> struct VoiceInitBufferEntry
{
    typename Cfg::voice_t *voice{nullptr}; ///< A pointer to the voice, owned by the responder

    /**
     * buffer_t is the typedef for the working group array you will receive
     * in init voices. Use `buffer_t &` rather than the array expansions.
     */
    using buffer_t = std::array<VoiceInitBufferEntry<Cfg>, Cfg::maxVoiceCount>;
};

namespace detail
{
template <typename Cfg, bool hasCont> struct ContinuationDataType
{
    using type = int;
};
template <typename Cfg> struct ContinuationDataType<Cfg, true>
{
    using type = typename Cfg::continuationData_t;
};
} // namespace detail

/**
 * VoiceInitInstructionsEntry is how the voice manager gives instructions to the synth
 * to start or restart a voice.
 *
 * @tparam Cfg the voice manager configuration trait
 * @tparam Responder optional responder type; if Cfg and Responder satisfy
 *         HasVoiceContinuationData, the entry carries a continuationData_t member,
 *         otherwise it carries an int.
 */
template <typename Cfg> struct VoiceInitInstructionsEntry
{
    enum struct Instruction
    {
        START, ///< Start a new voice at this entry
        SKIP,  ///< Skip this voice altogether. The voice manager has discarded it
    } instruction{Instruction::START};

    bool fromPlayingVoice{false};
    static constexpr bool hasContinuationData = HasVoiceContinuationData<Cfg>;
    using continuationData_t =
        typename detail::ContinuationDataType<Cfg, hasContinuationData>::type;
    continuationData_t continuationData{};

    using buffer_t = std::array<VoiceInitInstructionsEntry<Cfg>, Cfg::maxVoiceCount>;
};

/**
 * VoiceBeginBufferEntry is the object which the responder needs to populate
 * in the voice begin creation lifecycle.
 *
 * @tparam Cfg the voice manager configuration trait
 */
template <typename Cfg> struct VoiceBeginBufferEntry
{
    uint64_t polyphonyGroup; ///< The polyphony group in which this voice participates

    /**
     * buffer_t is the typedef for the working group array you will receive
     * in init voices. Use `buffer_t &` rather than the array expansions.
     */
    using buffer_t = std::array<VoiceBeginBufferEntry<Cfg>, Cfg::maxVoiceCount>;
};

/**
 * VoiceManager is the main class used for voice management, and the sole public API.
 * The voice manager has the following features
 * - blah
 * - blah
 * - blah
 *
 * The VoiceManager collaborates with your synth through three
 *
 * @tparam Cfg A configuration trait, setting the hard (physical) voice limit and voice type
 * @tparam Responder A class responsible for responding to voice-level activities such as creation,
 * termination, setting of voice level properties, and so forth
 * @tparam MonoResponder A class responsible for responding to monophonic activities such as MIDI CC
 * and Channel PitchBend (which are monophonic in non-MPE mode)
 */
template <typename Cfg, typename Responder, typename MonoResponder> struct VoiceManager
{
    typedef VoiceInitInstructionsEntry<Cfg> initInstruction_t;

    enum struct MIDI1Dialect
    {
        MIDI1,
        MIDI1_MPE
    } dialect{MIDI1Dialect::MIDI1};

    /**
     * What a polyphony group does when a key it is already sounding is struck again.
     * Set per group with setRepeatedKeyMode.
     */
    enum struct RepeatedKeyMode
    {
        MULTI_VOICE, ///< start another voice alongside the sounding ones
        PIANO,       ///< retrigger a releasing or sustained voice in place, keeping its state
        MONO_PER_KEY ///< end the voices sounding on that key, held or not, and start fresh
                     ///< ones. Only applies to POLY_VOICES groups.
    };

    /**
     * The voice manager can either run in a mode where it manages to voice limits in a polyphonic
     * mode (but multi-voice notes still steal together) or can manage to a single note with
     * essentially unlimited voices. This is controlled by the group PlayMode.
     */
    enum struct PlayMode
    {
        POLY_VOICES, ///< The voice manager manages voice counts from any number of keys in piano
                     ///< mode
        MONO_NOTES ///< The voice manager makes sure the consequence of only one key is playing at a
                   ///< time, independent of voices
    };

    /**
     * Mono Playmode is somewhat ambiguous, meaning many things. So let's enumerate the features.
     * Hope we have fewer than 64. Even though these are using the bits as features they are not all
     * possible to be active simultaneously. As well as distinct bit values, we provide a few
     * preset | combinations of flags for common use cases.
     */
    enum struct MonoPlayModeFeatures : uint64_t
    {
        NONE = 0,
        MONO_RETRIGGER = 1 << 0, ///< A new keypress triggers a new voice
        MONO_LEGATO = 1 << 1,    ///< A new keypress moves the playing voice

        ON_RELEASE_TO_LATEST = 1 << 2,  ///< mono release return to latest
        ON_RELEASE_TO_HIGHEST = 1 << 3, ///< release to highest
        ON_RELEASE_TO_LOWEST = 1 << 4,  ///< release to lowest

        MONO_AUTO_LEGATO = 1 << 5, ///< Move the playing voice while a key or the sustain pedal
                                   ///< holds it; otherwise trigger a new voice as MONO_RETRIGGER

        NATURAL_MONO = MONO_RETRIGGER | ON_RELEASE_TO_LATEST, ///< What a 'mono' button would do
        NATURAL_LEGATO = MONO_LEGATO | ON_RELEASE_TO_LATEST,  ///< What a 'legato' button would do
        NATURAL_AUTO_LEGATO = MONO_AUTO_LEGATO | ON_RELEASE_TO_LATEST,
    };

    /**
     * StealingPriorityMode determines how to pick a voice to steal when an appropriate voice or
     * note limit is met.  HIGHEST and LOWEST are in midi-key space.
     */
    enum struct StealingPriorityMode
    {
        OLDEST,
        HIGHEST,
        LOWEST
    };

    /**
     * MonoPriorityMode determines which note "wins" in MONO_NOTES and MONO_LEGATO modes when a
     * new note-on arrives while a voice is already playing.
     * LATEST: the new note always takes over (default).
     * HIGHEST: the new note only takes over if its key is strictly higher than the current voice.
     * LOWEST:  the new note only takes over if its key is strictly lower than the current voice.
     */
    enum struct MonoPriorityMode
    {
        LATEST,
        HIGHEST,
        LOWEST
    };

    int8_t mpeGlobalChannel{0};
    static constexpr int8_t mpeTimbreCC{74};

    Responder &responder;
    MonoResponder &monoResponder;
    VoiceManager(Responder &r, MonoResponder &m);

    void registerVoiceEndCallback();

    bool processNoteOnEvent(int16_t port, int16_t channel, int16_t key, int32_t noteid,
                            float velocity, float retune) SST_VOICEMANAGER_NONBLOCKING;

    void processNoteOffEvent(int16_t port, int16_t channel, int16_t key, int32_t noteid,
                             float velocity) SST_VOICEMANAGER_NONBLOCKING;

    void updateSustainPedal(int16_t port, int16_t channel,
                            int8_t level) SST_VOICEMANAGER_NONBLOCKING;

    void routeMIDIPitchBend(int16_t port, int16_t channel,
                            int16_t pb14bit) SST_VOICEMANAGER_NONBLOCKING;

    void routeMIDI1CC(int16_t port, int16_t channel, int8_t cc,
                      int8_t val) SST_VOICEMANAGER_NONBLOCKING;

    void routePolyphonicAftertouch(int16_t port, int16_t channel, int16_t key,
                                   int8_t pat) SST_VOICEMANAGER_NONBLOCKING;

    void routeChannelPressure(int16_t port, int16_t channel,
                              int8_t pat) SST_VOICEMANAGER_NONBLOCKING;
    void routeNoteExpression(int16_t port, int16_t channel, int16_t key, int32_t noteid,
                             int32_t expression, double value) SST_VOICEMANAGER_NONBLOCKING;

    void routePolyphonicParameterModulation(int16_t port, int16_t channel, int16_t key,
                                            int32_t voiceid, uint32_t parameter,
                                            double value) SST_VOICEMANAGER_NONBLOCKING;
    void routeMonophonicParameterModulation(int16_t port, int16_t channel, int16_t key,
                                            uint32_t parameter,
                                            double value) SST_VOICEMANAGER_NONBLOCKING;

    [[nodiscard]] size_t getVoiceCount() const SST_VOICEMANAGER_NONBLOCKING;
    [[nodiscard]] size_t getGatedVoiceCount() const SST_VOICEMANAGER_NONBLOCKING;
    void allNotesOff() SST_VOICEMANAGER_NONBLOCKING;
    void allSoundsOff() SST_VOICEMANAGER_NONBLOCKING;
    void allSoundsOffMatching(std::function<bool(typename Cfg::voice_t *)>)
        SST_VOICEMANAGER_NONBLOCKING;

    /**
     * Pass as the parent to setPolyphonyGroupParent to detach a group, making it a root
     * whose only super-constraint is the global voice pool.
     */
    static constexpr uint64_t noPolyphonyGroupParent{std::numeric_limits<uint64_t>::max()};

    /**
     * Pre-allocate the per-port voice-tracking state for `port`. Port 0 is always pre-allocated.
     * For any other port this MUST be called (off the audio thread) before sending note events to
     * that port: the note-event API is tagged non-blocking and will not lazily create the per-port
     * state, so a note on an unguaranteed port would violate that constraint and allocate.
     */
    void guaranteePort(int16_t port);
    void guaranteeGroup(uint64_t groupId);
    void setPolyphonyGroupVoiceLimit(uint64_t groupId, int32_t limit);
    [[nodiscard]] int32_t
    getPolyphonyGroupVoiceLimit(uint64_t groupId) const SST_VOICEMANAGER_NONBLOCKING;

    /**
     * Make childGroup count its voices against parentGroup (and every ancestor above it),
     * forming a hierarchy. A voice still belongs to exactly one group but is budgeted by
     * the whole ancestor chain. Pass noPolyphonyGroupParent to detach. Returns false
     * (no-op) if it would create a cycle, or if the parent is MONO (only leaf groups may
     * be MONO).
     */
    bool setPolyphonyGroupParent(uint64_t childGroup, uint64_t parentGroup);
    /**
     * Set a group's play mode. Returns false (leaving the group unchanged) if a MONO mode
     * is requested for a group that has children, since only leaf groups may be MONO.
     */
    bool setPlaymode(uint64_t groupId, PlayMode pm,
                     uint64_t features = static_cast<uint64_t>(MonoPlayModeFeatures::NONE));
    [[nodiscard]] PlayMode getPlaymode(uint64_t groupId) const SST_VOICEMANAGER_NONBLOCKING;
    void setStealingPriorityMode(uint64_t groupId, StealingPriorityMode pm);
    void setRepeatedKeyMode(uint64_t groupId, RepeatedKeyMode rkm);
    [[nodiscard]] RepeatedKeyMode
    getRepeatedKeyMode(uint64_t groupId) const SST_VOICEMANAGER_NONBLOCKING;
    void setMonoPriorityMode(uint64_t groupId, MonoPriorityMode pm);

    std::array<std::array<bool, 128>, 16> heldMIDIKeyByChannel;

  private:
    struct Details;
    Details details;
};
} // namespace sst::voicemanager

static_assert(__cplusplus >= 202002L, "Surge team libraries have moved to C++ 20");

#include "voicemanager_impl.h"

#endif // INCLUDE_SST_VOICEMANAGER_VOICEMANAGER_H
