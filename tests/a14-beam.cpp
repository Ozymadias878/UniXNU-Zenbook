// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14Beam.h against a model of the display controller:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-beam.cpp -o /tmp/a14-beam && /tmp/a14-beam
#include "A14Beam.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <string>

struct Model {
    static constexpr uint32_t row = 1040, total = 1236, first = 36, height = 1200, at = 0x39000;
    std::map<uint32_t, uint32_t> regs{{at, 1}, {at + 0x8, row << 16 | 32}, {at + 0xc, row * total}, {at + 0x1c, row * first + 80},
                                      {at + 0x24, row * (first + height) + 79}, {at + 0xa8, 3}, {0x34000, 0}};
    std::map<uint32_t, uint32_t> clock{{0x9000, 0x80000000}, {0x80a8, 1}, {0x800c, 1}, {0x8024, 1}};
    double refresh = 16.6667e6;      // ns
    double time = 5e6;
    bool dead = false;
    unsigned touched = 0;
    std::mt19937 random{7};
    uint32_t lateUs = 60;
    std::string log;
    double rowsAt(double t) const { return t / refresh * total; }
    uint32_t display(uint32_t reg) {
        ++touched;
        time += 300;
        if (reg != at + 0xb0) return regs[reg];
        return dead || !regs[at + 0xa8] ? 517 : uint32_t(uint64_t(rowsAt(time)) % total);
    }
    void display(uint32_t reg, uint32_t value) { assert(reg == at + 0xa8 && value == 3); regs[reg] = value; }
    uint32_t clocks(uint32_t reg) { return clock[reg]; }
    uint64_t now() { return uint64_t(time); }
    void sleep(uint32_t us) { time += us * 1e3 + random() % (lateUs * 1000); }
    void pause(uint32_t us) { time += us * 1e3; }
    template<class... T> void say(const char *format, T... values) {
        char text[300];
        const int n = snprintf(text, sizeof(text), format, values...);
        assert(n > 0 && n < int(sizeof(text)));
        log += text;
    }
    // Whether a copy from now on that takes `us` shows two pictures in one refresh: the rows are written top to bottom at an even pace.
    bool torn(double us) const {
        int changes = 0, before[3] = {-1, -1, -1};
        const double begin = rowsAt(time) - first;
        const uint64_t refreshes = uint64_t(begin / total);
        for (uint32_t y = 0; y < height; ++y) {
            const double written = time + us * 1e3 * y / height;
            for (int k = 0; k < 3; ++k) {
                const double read = (double(refreshes + k) * total + first + y) / total * refresh;
                const int fresh = read >= written;
                if (before[k] >= 0 && fresh != before[k]) ++changes;
                before[k] = fresh;
            }
        }
        return changes;
    }
};

static unsigned play(Model &m, a14::Beam<Model> &beam, double least, double most, unsigned pictures)
{
    unsigned torn = 0;
    for (unsigned i = 0; i < pictures; ++i) {
        m.time += m.random() % 20000 * 1e3;      // the picture comes at any time
        const uint32_t at = beam.wait();
        m.time += m.random() % 100 * 1e3;        // the copying threads wake up
        const double us = least + (most - least) * (m.random() % 1000) / 1000;
        torn += m.torn(us);
        m.time += us * 1e3;
        beam.copied(at, uint32_t(us));
    }
    return torn;
}

int main()
{
    {   // without waiting, copies tear
        Model m;
        unsigned torn = 0;
        for (unsigned i = 0; i < 1000; ++i) { m.time += m.random() % 20000 * 1e3; torn += m.torn(3300); }
        printf("without waiting: %u of 1000 torn\n", torn);
        assert(torn > 100);
    }
    for (const double copy : {1500.0, 3300.0, 6000.0, 9000.0}) {
        for (const double hz : {60.0, 48.0, 90.0}) {
            Model m;
            m.refresh = 1e9 / hz;
            a14::Beam<Model> beam{m};
            assert(beam.find(1197) && beam.total == Model::total && beam.first == Model::first && beam.height == Model::height);
            const double measured = double(beam.lineNs) * Model::total;
            assert(measured > m.refresh * 0.98 && measured < m.refresh * 1.02);
            play(m, beam, copy, copy * 1.2, 50);        // it learns how long copies take
            beam.waits = beam.waitedUs = beam.early = beam.late = 0;
            const unsigned torn = play(m, beam, copy, copy * 1.2, 2000);
            printf("copy %.0f us at %.0f Hz: %u of 2000 torn, %u us waited, missed %u early %u late %u\n", copy, hz, torn,
                   beam.waitedUs / beam.waits, beam.missed, beam.early, beam.late);
            if (copy * 1.2 + 300 < 1e6 / hz * 0.9) assert(torn <= 2 && beam.missed <= 2 && beam.waitedUs / beam.waits < 1e6 / hz);
        }
    }
    {   // threads that wake up late
        Model m;
        m.lateUs = 1500;
        a14::Beam<Model> beam{m};
        assert(beam.find(1200));
        play(m, beam, 3100, 3500, 50);
        const unsigned torn = play(m, beam, 3100, 3500, 2000);
        printf("up to 1.5 ms late: %u of 2000 torn, missed %u\n", torn, beam.missed);
        assert(torn <= 2 && beam.missed < 20);
    }
    for (const uint32_t late : {20u, 600u, 1200u}) {   // pictures of the panel's own size (a14-usb-70: 377 to 929 us, one in three missed)
        Model m;
        m.lateUs = late;
        a14::Beam<Model> beam{m};
        assert(beam.find(1197));
        play(m, beam, 377, 929, 50);
        beam.waits = beam.waitedUs = beam.missed = 0;
        const unsigned torn = play(m, beam, 377, 929, 2000);
        printf("copies of 0.4 to 0.9 ms, sleeps up to %u us late: %u of 2000 torn, %u us waited, missed %u\n", late, torn, beam.waitedUs / beam.waits, beam.missed);
        assert(torn < 20 && beam.missed < 20 && beam.waitedUs / beam.waits < 12000);
    }
    {   // cores that change their clocks: mostly slow copies, and now and then a fast one
        Model m;
        a14::Beam<Model> beam{m};
        assert(beam.find(1200));
        unsigned torn = 0;
        for (unsigned i = 0; i < 2000; ++i) torn += i % 40 ? play(m, beam, 3600, 4600, 1) : play(m, beam, 2200, 2300, 1);
        printf("copies of 2.2 to 4.6 ms: %u of 2000 torn, %u us waited, early %u late %u\n", torn, beam.waitedUs / beam.waits, beam.early, beam.late);
        assert(torn <= 2);
    }
    {   // the firmware left the counter off
        Model m;
        m.regs[Model::at + 0xa8] = 0;
        a14::Beam<Model> beam{m};
        assert(beam.find(1200) && m.regs[Model::at + 0xa8] == 3);
    }
    {   // no counter at all, now or later
        Model m;
        m.dead = true;
        a14::Beam<Model> beam{m};
        assert(!beam.find(1200) && !beam.wait());
        Model n;
        a14::Beam<Model> other{n};
        assert(other.find(1200));
        n.dead = true;
        for (unsigned i = 0; i < 20; ++i) other.wait();
        assert(!other.on);
    }
    {   // when a refresh began
        Model m;
        a14::Beam<Model> beam{m};
        assert(!beam.refreshBegan() && beam.find(1200));
        const double shift = double(Model::first) / Model::total * m.refresh;
        double worst = 0;
        uint64_t last = 0;
        for (unsigned i = 0; i < 20000; ++i) {
            m.time += m.random() % 40000 * 1e3;
            const uint64_t began = beam.refreshBegan();
            const double refreshes = (double(began) - shift) / m.refresh, off = std::fabs(refreshes - std::round(refreshes)) * m.refresh;
            worst = off > worst ? off : worst;
            assert(began <= m.time && m.time - began < m.refresh * 1.02);
            assert(!last || began == last || double(began - last) > m.refresh * 0.98);
            last = began;
        }
        printf("a refresh began: at most %.0f us off, asked twice in one %u times\n", worst / 1e3, beam.again);
        assert(worst < 300e3 && beam.again > 1000 && beam.came[0] && beam.came[1] && beam.came[2] && beam.came[3]);
    }
    {   // a display without its clock is not touched; another panel is not ours
        Model m;
        m.clock[0x80a8] = 0x80000000;
        a14::Beam<Model> beam{m};
        assert(!beam.find(1200) && !m.touched);
        Model n;
        a14::Beam<Model> other{n};
        assert(!other.find(1080));
    }
    puts("a14-beam: PASS");
}
