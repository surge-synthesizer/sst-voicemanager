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

#include "catch2.hpp"

#include "sst/voicemanager/voicemanager.h"
#include "test_player.h"

/*
 * Auto legato moves the playing voice while it is gated - a key or the sustain pedal holds
 * it - and starts a new voice, as mono does, once it is not.
 */

using ALTP = TestPlayer<32, false>;
using al_vm_t = ALTP::voiceManager_t;

static void setAutoLegato(al_vm_t &vm, uint64_t release = static_cast<uint64_t>(
                                           al_vm_t::MonoPlayModeFeatures::ON_RELEASE_TO_LATEST))
{
    REQUIRE(vm.setPlaymode(0, al_vm_t::PlayMode::MONO_NOTES,
                           static_cast<uint64_t>(al_vm_t::MonoPlayModeFeatures::MONO_AUTO_LEGATO) |
                               release));
}

TEST_CASE("Auto Legato - Single Key Releases")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    vm.setPlaymode(0, al_vm_t::PlayMode::MONO_NOTES,
                   (uint64_t)al_vm_t::MonoPlayModeFeatures::NATURAL_AUTO_LEGATO);

    REQUIRE_NO_VOICES;
    vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 0);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - Overlapping Notes Move One Voice")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    setAutoLegato(vm);

    vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
    tp.processFor(2);
    vm.processNoteOnEvent(0, 0, 62, -1, 0.8, 0);
    tp.processFor(2);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 62 && v.originalKey() == 60 && v.creationCount == 1);

    vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
    tp.processFor(2);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 62 && v.creationCount == 1);

    vm.processNoteOffEvent(0, 0, 62, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 0);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - A Gap Starts A New Voice")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    setAutoLegato(vm);

    vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
    tp.processFor(2);
    vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(1, 0);

    INFO("The released voice is still sounding; a legato group would move it, we start fresh");
    vm.processNoteOnEvent(0, 0, 62, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 62 && v.originalKey() == 62 && v.creationCount == 2);

    vm.processNoteOffEvent(0, 0, 62, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 0);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - A Gap After A Phrase Starts A New Voice")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    setAutoLegato(vm);

    vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
    vm.processNoteOnEvent(0, 0, 62, -1, 0.8, 0);
    vm.processNoteOnEvent(0, 0, 64, -1, 0.8, 0);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 64 && v.creationCount == 1);

    vm.processNoteOffEvent(0, 0, 64, -1, 0.8);
    REQUIRE_VOICE_MATCH(1, v.key() == 62 && v.creationCount == 1);
    vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
    vm.processNoteOffEvent(0, 0, 62, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 0);

    vm.processNoteOnEvent(0, 0, 65, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 65 && v.creationCount == 2);

    INFO("and overlapping again moves that new voice");
    vm.processNoteOnEvent(0, 0, 67, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 67 && v.originalKey() == 65 && v.creationCount == 2);

    vm.processNoteOffEvent(0, 0, 65, -1, 0.8);
    vm.processNoteOffEvent(0, 0, 67, -1, 0.8);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - Multi-voice Notes")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    setAutoLegato(vm);

    vm.processNoteOnEvent(0, 0, 90, -1, 0.9, 0);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(3, 3);

    vm.processNoteOnEvent(0, 0, 92, -1, 0.9, 0);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(3, 3);
    REQUIRE_VOICE_MATCH(3, v.key() == 92 && v.originalKey() == 90 && v.creationCount <= 3);

    vm.processNoteOffEvent(0, 0, 90, -1, 0.9);
    vm.processNoteOffEvent(0, 0, 92, -1, 0.9);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(3, 0);

    vm.processNoteOnEvent(0, 0, 94, -1, 0.9, 0);
    REQUIRE_VOICE_COUNTS(3, 3);
    REQUIRE_VOICE_MATCH(3, v.key() == 94 && v.originalKey() == 94 && v.creationCount > 3);

    vm.processNoteOffEvent(0, 0, 94, -1, 0.9);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - Release Priority Moves Within The Phrase")
{
    auto tp = ALTP();
    auto &vm = tp.voiceManager;
    setAutoLegato(vm, static_cast<uint64_t>(al_vm_t::MonoPlayModeFeatures::ON_RELEASE_TO_HIGHEST));
    vm.setMonoPriorityMode(0, al_vm_t::MonoPriorityMode::HIGHEST);

    vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
    INFO("A lower note loses to the gated voice");
    vm.processNoteOnEvent(0, 0, 58, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 60 && v.creationCount == 1);

    INFO("Releasing 60 moves the voice to the held 58");
    vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 58 && v.creationCount == 1);

    vm.processNoteOffEvent(0, 0, 58, -1, 0.8);
    REQUIRE_VOICE_COUNTS(1, 0);

    INFO("A released voice can't block a lower note, which starts a new voice");
    vm.processNoteOnEvent(0, 0, 50, -1, 0.8, 0);
    REQUIRE_VOICE_COUNTS(1, 1);
    REQUIRE_VOICE_MATCH(1, v.key() == 50 && v.creationCount == 2);

    vm.processNoteOffEvent(0, 0, 50, -1, 0.8);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}

TEST_CASE("Auto Legato - Sustain Pedal Counts As Held")
{
    SECTION("A pedal-held voice moves")
    {
        auto tp = ALTP();
        auto &vm = tp.voiceManager;
        setAutoLegato(vm);

        vm.updateSustainPedal(0, 0, 120);
        vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
        vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
        tp.processFor(10);
        REQUIRE_VOICE_COUNTS(1, 1);

        vm.processNoteOnEvent(0, 0, 62, -1, 0.8, 0);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 62 && v.creationCount == 1);

        vm.processNoteOffEvent(0, 0, 62, -1, 0.8);
        REQUIRE_VOICE_COUNTS(1, 1);
        vm.processNoteOnEvent(0, 0, 64, -1, 0.8, 0);
        REQUIRE_VOICE_MATCH(1, v.key() == 64 && v.creationCount == 1);
        vm.processNoteOffEvent(0, 0, 64, -1, 0.8);

        vm.updateSustainPedal(0, 0, 0);
        REQUIRE_VOICE_COUNTS(1, 0);
        tp.processFor(10);
        REQUIRE_NO_VOICES;

        vm.processNoteOnEvent(0, 0, 65, -1, 0.8, 0);
        REQUIRE_VOICE_MATCH(1, v.key() == 65 && v.creationCount == 2);
        vm.processNoteOffEvent(0, 0, 65, -1, 0.8);
        tp.processFor(10);
        REQUIRE_NO_VOICES;
    }

    SECTION("Pedal up leaves a voice on a held key gated")
    {
        auto tp = ALTP();
        auto &vm = tp.voiceManager;
        setAutoLegato(vm);

        vm.updateSustainPedal(0, 0, 120);
        vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
        vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
        vm.processNoteOnEvent(0, 0, 72, -1, 0.8, 0);
        REQUIRE_VOICE_MATCH(1, v.key() == 72 && v.creationCount == 1);

        vm.updateSustainPedal(0, 0, 0);
        tp.processFor(10);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 72 && v.creationCount == 1);

        vm.processNoteOffEvent(0, 0, 72, -1, 0.8);
        REQUIRE_VOICE_COUNTS(1, 0);
        tp.processFor(10);
        REQUIRE_NO_VOICES;
    }

    SECTION("Releasing under the pedal returns to a held key")
    {
        auto tp = ALTP();
        auto &vm = tp.voiceManager;
        setAutoLegato(vm);

        vm.processNoteOnEvent(0, 0, 60, -1, 0.8, 0);
        vm.updateSustainPedal(0, 0, 120);
        vm.processNoteOnEvent(0, 0, 64, -1, 0.8, 0);
        REQUIRE_VOICE_MATCH(1, v.key() == 64 && v.creationCount == 1);
        vm.processNoteOffEvent(0, 0, 64, -1, 0.8);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 60 && v.creationCount == 1);

        vm.updateSustainPedal(0, 0, 0);
        tp.processFor(2);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 60 && v.creationCount == 1);

        vm.processNoteOffEvent(0, 0, 60, -1, 0.8);
        REQUIRE_VOICE_COUNTS(1, 0);
        tp.processFor(10);
        REQUIRE_NO_VOICES;
    }

    SECTION("Pedal up moves a voice off a pedal-only key without a new voice")
    {
        auto tp = ALTP();
        auto &vm = tp.voiceManager;
        setAutoLegato(vm,
                      static_cast<uint64_t>(al_vm_t::MonoPlayModeFeatures::ON_RELEASE_TO_HIGHEST));
        vm.setMonoPriorityMode(0, al_vm_t::MonoPriorityMode::HIGHEST);

        vm.updateSustainPedal(0, 0, 120);
        vm.processNoteOnEvent(0, 0, 64, -1, 0.8, 0);
        vm.processNoteOffEvent(0, 0, 64, -1, 0.8);

        INFO("58 loses to the pedal-held 64 but stays down");
        vm.processNoteOnEvent(0, 0, 58, -1, 0.8, 0);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 64 && v.creationCount == 1);

        vm.updateSustainPedal(0, 0, 0);
        tp.processFor(2);
        REQUIRE_VOICE_COUNTS(1, 1);
        REQUIRE_VOICE_MATCH(1, v.key() == 58 && v.creationCount == 1);

        vm.processNoteOffEvent(0, 0, 58, -1, 0.8);
        REQUIRE_VOICE_COUNTS(1, 0);
        tp.processFor(10);
        REQUIRE_NO_VOICES;
    }
}

TEST_CASE("Auto Legato - Mixed With Legato And Mono Groups")
{
    auto tp = ThreeGroupsEveryKey<32, false>();
    using vm_t = ThreeGroupsEveryKey<32, false>::voiceManager_t;
    auto &vm = tp.voiceManager;

    vm.setPlaymode(2112, vm_t::PlayMode::MONO_NOTES,
                   (uint64_t)vm_t::MonoPlayModeFeatures::NATURAL_AUTO_LEGATO);
    vm.setPlaymode(90125, vm_t::PlayMode::MONO_NOTES,
                   (uint64_t)vm_t::MonoPlayModeFeatures::NATURAL_MONO);
    vm.setPlaymode(8675309, vm_t::PlayMode::MONO_NOTES,
                   (uint64_t)vm_t::MonoPlayModeFeatures::NATURAL_LEGATO);

    vm.processNoteOnEvent(0, 0, 60, -1, 0.9, 0);
    vm.processNoteOffEvent(0, 0, 60, -1, 0.9);
    tp.processFor(1);
    REQUIRE_VOICE_COUNTS(3, 0);

    vm.processNoteOnEvent(0, 0, 62, -1, 0.9, 0);
    tp.processFor(1);
    INFO("Mono and auto legato start fresh, legato moves its releasing voice");
    REQUIRE_VOICE_COUNTS(3, 3);
    REQUIRE_VOICE_MATCH(3, v.key() == 62);
    REQUIRE_VOICE_MATCH(1, v.originalKey() == 60);

    vm.processNoteOffEvent(0, 0, 62, -1, 0.9);
    tp.processFor(10);
    REQUIRE_NO_VOICES;
}
