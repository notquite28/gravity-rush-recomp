#include "../app/src/main/cpp/gr_pacing_window.h"

#include <cassert>

int main() {
    GrPacingWindow window;
    int64_t sample[GrPacingWindow::CAPACITY];
    uint64_t now = 1;
    window.note(now);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 0);
    window.note(now += 10);
    window.note(now += 20);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 2);
    assert(sample[0] == 10 && sample[1] == 20);
    window.note(now += 30);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 1 && sample[0] == 30);

    // Drain across the array boundary without losing the first or last interval.
    for (unsigned i = 1; i <= GrPacingWindow::CAPACITY; ++i) window.note(now += i);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == GrPacingWindow::CAPACITY);
    for (unsigned i = 1; i <= GrPacingWindow::CAPACITY; ++i) assert(sample[i - 1] == i);

    for (unsigned i = 1; i <= GrPacingWindow::CAPACITY + 1; ++i) window.note(now += i);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == GrPacingWindow::OVERFLOW);
    window.note(now += 40);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 1 && sample[0] == 40);

    // Legacy drains keep the recent tail even if the caller only has room for one interval.
    window.note(now += 50);
    window.note(now += 60);
    assert(window.drain(sample, 1, false) == 1 && sample[0] == 60);

    window.note(now += 70);
    window.reset();
    window.note(now += 1000);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 0);
    window.note(now + 80);
    assert(window.drain(sample, GrPacingWindow::CAPACITY, true) == 1 && sample[0] == 80);
}
