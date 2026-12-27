#pragma once
#include <stdint.h>

namespace x1e_video {

struct EmitWindow {
    static constexpr uint64_t capacity = 32;
    uint64_t submitted = 0;
    uint64_t completed = 0;
    uint64_t request = 0;
    int32_t firstError = 0;

    bool full() const { return submitted - completed >= capacity; }

    bool reserve(uint64_t &sequence)
    {
        if (full())
            return false;
        sequence = submitted++;
        return true;
    }

    void noteError(int32_t error)
    {
        if (!firstError)
            firstError = error;
    }

    bool finish(uint64_t ack, int32_t error)
    {
        if (!ack || ack != request)
            return false;
        noteError(error);
        request = 0;
        ++completed;
        return true;
    }

    bool drained() const { return submitted == completed && !request; }

    int32_t takeError()
    {
        const int32_t error = firstError;
        firstError = 0;
        return error;
    }
};

}
