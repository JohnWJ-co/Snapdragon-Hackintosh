#include "daemon/X1EEmitWindow.h"
#include <cassert>
#include <cstdio>

int main()
{
    x1e_video::EmitWindow window;
    uint64_t sequence = 0;
    assert(window.drained());
    for (uint64_t index = 0; index < window.capacity; ++index) {
        assert(window.reserve(sequence));
        assert(sequence == index);
    }
    assert(window.full() && !window.reserve(sequence));
    assert(!window.drained());
    assert(!window.finish(0, -1));
    window.request = 1;
    assert(!window.finish(2, -2));
    assert(!window.reserve(sequence));
    assert(window.finish(1, -3));
    assert(!window.finish(1, 0));
    assert(!window.full());
    assert(window.reserve(sequence) && sequence == window.capacity);
    for (uint64_t request = 2; request <= window.capacity + 1; ++request) {
        window.request = request;
        assert(!window.finish(request - 1, -4));
        assert(window.finish(request, request == 3 ? -5 : 0));
    }
    assert(window.drained() && window.takeError() == -3);
    assert(!window.takeError());
    assert(window.reserve(sequence));
    window.noteError(-6);
    assert(!window.drained());
    window.request = 100;
    assert(window.finish(100, 0));
    assert(window.drained() && window.takeError() == -6);
    puts("PASS encoder capacity, missing and late ACKs, drain and error propagation");
}
