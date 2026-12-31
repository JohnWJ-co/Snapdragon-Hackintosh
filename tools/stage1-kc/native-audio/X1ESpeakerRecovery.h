#pragma once
#include <stdint.h>

namespace x1e_audio {

// Decides when to reset the amplifiers and start playback again. A WSA884x that
// saw a bad clock keeps its fault latched and stays silent until it is reset.
struct SpeakerRecovery {
    static constexpr uint32_t kTries = 3u;       // resets per playback request
    static constexpr uint32_t kRetryMs = 200u;   // doubles after each failure
    static constexpr uint32_t kCheckMs = 2000u;  // while playing
    static constexpr uint32_t kBadChecks = 2u;   // in a row
    static constexpr uint32_t kConfirmMs = 100u; // after the first bad one
    static constexpr uint32_t kSteadyMs = 30000u;

    uint32_t tries = 0;
    uint32_t badRun = 0;
    uint64_t retryAt = 0;
    uint64_t checkAt = 0;
    uint64_t startedAt = 0;

    void idle() { tries = badRun = 0; }

    void failed(uint64_t now)
    {
        if (tries <= kTries)
            ++tries;
        badRun = 0;
        retryAt = now + ((uint64_t)kRetryMs << (tries - 1u));
    }

    bool retryDue(uint64_t now) const { return tries && tries <= kTries && now >= retryAt; }

    void started(uint64_t now)
    {
        startedAt = now;
        checkAt = now + kCheckMs;
        badRun = 0;
    }

    bool checkDue(uint64_t now)
    {
        if (now < checkAt)
            return false;
        checkAt = now + kCheckMs;
        return true;
    }

    // Returns true when playback must be restarted.
    bool checked(uint64_t now, bool bad)
    {
        badRun = bad ? badRun + 1u : 0u;
        if (bad)
            checkAt = now + kConfirmMs;
        if (!bad && now - startedAt >= kSteadyMs)
            tries = 0;
        return badRun >= kBadChecks;
    }
};

}
