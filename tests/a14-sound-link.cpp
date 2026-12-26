// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-sound-link.cpp && ./a.out
#include "A14SoundLink.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

// Both ends of the link over the same memory. The other end plays the audio processor, whose framework is ready at the third question.
struct End {
    QcomGlink glink = {};
    std::vector<uint8_t> room = std::vector<uint8_t>(512 * 20);
    QcomGlinkChannel *channel = nullptr;
    std::vector<std::vector<uint32_t>> got;
};
static void state(void *, QcomGlinkChannel *, int) {}
static void receive(void *end, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    std::vector<uint32_t> words(length / 4);
    if (length) std::memcpy(words.data(), data, 4 * words.size());
    static_cast<End *>(end)->got.push_back(words);
}

int main()
{
    static uint32_t at[8];
    static uint8_t out[16384], in[16384];
    End us, dsp;
    const QcomGlinkClient client = {state, receive};
    qcom_glink_init(&us.glink, {at + 1, at, out, sizeof out}, {at + 3, at + 2, in, sizeof in}, nullptr, nullptr);
    qcom_glink_init(&dsp.glink, {at + 3, at + 2, in, sizeof in}, {at + 1, at, out, sizeof out}, nullptr, nullptr);
    us.channel = qcom_glink_channel(&us.glink, "adsp_apps", 512, 20, us.room.data(), &client, &us, 0);
    dsp.channel = qcom_glink_channel(&dsp.glink, "adsp_apps", 512, 20, dsp.room.data(), &client, &dsp, 1);
    QcomGlinkChannel *other = qcom_glink_channel(&dsp.glink, "PMIC_RTR_ADSP_APPS", 512, 0, nullptr, &client, &dsp, 1);

    a14::SoundTalk talk;
    uint32_t question[a14::SoundTalk::kMost], words = 0, now = 0, states = 0, lost = 0;
    std::vector<std::vector<uint32_t>> asked;
    for (; now < 20000 && !talk.done(); now += 2) {
        CHECK(qcom_glink_poll(&us.glink) >= 0 && qcom_glink_poll(&dsp.glink) >= 0);
        for (const auto &w : us.got) CHECK(talk.answer(now, w.data(), uint32_t(w.size())));
        us.got.clear();
        for (const auto &w : dsp.got) {
            asked.push_back(w);
            CHECK(w.size() >= 6 && w[0] == (w.size() * 4 << 8 | 0x60));
            if (asked.size() == 2) { ++lost; continue; }  // one answer gets lost
            std::vector<uint32_t> reply = {0, 3 | 2 << 8, w[3], w[2], w[4], 0, 0, 0};
            if (w[5] == 0x01001021) { reply[5] = 0x02001007; reply[6] = ++states >= 3; }
            else reply[5] = 0x02001002;
            reply[0] = uint32_t(reply.size() * 4) << 8 | 0x60;
            CHECK(qcom_glink_send(&dsp.glink, dsp.channel, reply.data(), uint32_t(reply.size() * 4)) == QcomGlinkOk);
        }
        dsp.got.clear();
        if (us.channel->up && !words) words = talk.next(now, question);
        if (words && qcom_glink_send(&us.glink, us.channel, question, 4 * words) == QcomGlinkOk) words = 0;
    }
    CHECK(talk.powered());
    CHECK(talk.step == a14::SoundTalk::kSteps && lost == 1 && states == 3 && asked.size() == 9 && now > 1000 && now < 2000 && talk.headphones());
    CHECK(us.glink.unknown_opens == 1 && !std::strcmp(us.glink.unknown_names, "PMIC_RTR_ADSP_APPS") && !other->up);
    CHECK(!us.glink.dropped && !dsp.glink.dropped);
    // As audioreach.h and q6prm.c have them: power for the registers, and the amplifiers' clock.
    const std::vector<uint32_t> state0 = {24 << 8 | 0x60, 0x302, 0x2001, 1, 1, 0x01001021};
    const std::vector<uint32_t> power = {60 << 8 | 0x60, 0x302, 0x2001, 2, 5, 0x0100100f, 0, 0, 0, 20, 2, 0x08001032, 4, 0, 1};
    const std::vector<uint32_t> clock = {76 << 8 | 0x60, 0x302, 0x2001, 2, 8, 0x0100100f, 0, 0, 0, 36, 2, 0x0800102c, 20, 0, 1, 0x314, 19200000, 1, 0};
    CHECK(asked[0] == state0 && asked[4] == power && asked[7] == clock && asked[8][15] == 0x312);

    // What is not the answer: nothing asked, another port, an old number, too short, a wrong size.
    a14::SoundTalk t;
    uint32_t a[7] = {28 << 8 | 0x60, 3 | 2 << 8, 1, 0x2001, 1, 0x02001007, 1};
    CHECK(!t.answer(0, a, 7) && t.next(0, question) == 6 && !t.next(1, question));
    a[3] = 5; CHECK(!t.answer(2, a, 7)); a[3] = 0x2001;
    a[4] = 0; CHECK(!t.answer(2, a, 7)); a[4] = 1;
    CHECK(!t.answer(2, a, 5) && !t.answer(2, a, 6) && t.answer(2, a, 7) && t.step == 1);
    // A no, or an answer of another kind, does not count as power.
    for (uint32_t step = 1; step < a14::SoundTalk::kSteps; ++step) {
        const uint32_t now = 1000 * step;
        CHECK(t.next(now, question));
        const uint32_t b[8] = {32 << 8 | 0x60, 3 | 2 << 8, 2, 0x2001, t.asks, step == 1 ? 0x02001005u : 0x02001002u, 0, step == 2};
        CHECK(t.answer(now, b, 8));
    }
    CHECK(t.done() && t.granted == 0x38 && !t.powered() && !t.headphones());

    // The speakers do not need the headphones' clock.
    a14::SoundTalk half;
    half.step = a14::SoundTalk::kSteps;
    half.granted = 0x1e;
    CHECK(half.powered() && !half.headphones());

    // Damaged messages must not reach outside of the memory (the sanitizers look).
    std::srand(1);
    for (unsigned round = 0; round < 20000; ++round) {
        End e;
        for (auto &b : in) b = uint8_t(std::rand() % 4 ? std::rand() % 16 : std::rand());
        qcom_glink_init(&e.glink, {at + 1, at, out, sizeof out}, {at + 3, at + 2, in, sizeof in}, nullptr, nullptr);
        e.channel = qcom_glink_channel(&e.glink, "adsp_apps", 512, 20, e.room.data(), &client, &e, 0);
        e.channel->remote_open = e.channel->rcid = 1;
        at[3] = uint32_t(std::rand()) % 20000;
        (void)qcom_glink_poll(&e.glink);
        at[1] = 0;
    }
    std::puts("A14 sound link PASS");
}
