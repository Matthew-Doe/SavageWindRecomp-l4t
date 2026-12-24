#include <assert.h>
#include "../runtime/landfall_npad.h"

int main(void) {
    LfNpadRegistration registration = {0};
    LfNpadPlayer player = {0};
    struct joycon_state state = {.connected = true, .buttons = 1, .sticks = {9, -8, 7, -6}};
    LfNpadState samples[LF_NPAD_HISTORY];
    uint32_t ids[] = {1, 0x20};
    assert(lf_npad_set_ids(&registration, ids, 2));
    assert(!lf_npad_publish(&registration, &player, &state));
    registration.active = true;
    registration.styles = LF_NPAD_FULLKEY;
    assert(!lf_npad_publish(&registration, &player, &state));

    ids[0] = 0;
    assert(lf_npad_set_ids(&registration, ids, 2));
    ids[1] = 8;
    assert(!lf_npad_set_ids(&registration, ids, 2));
    assert(!lf_npad_publish(&registration, NULL, &state));
    assert(lf_npad_publish(&registration, &player, &state));
    assert(player.style == LF_NPAD_FULLKEY);
    state.buttons = 0;
    memset(state.sticks, 0, sizeof state.sticks);
    assert(lf_npad_publish(&registration, &player, &state));
    assert(lf_npad_read(&player, samples, LF_NPAD_HISTORY) == 2);
    assert(samples[0].buttons == 0 && samples[1].buttons == 1);
    assert(samples[1].sticks[1] == -8);
    assert(samples[0].sampling_number == samples[1].sampling_number + 1);

    state = (struct joycon_state){0};
    assert(lf_npad_publish(&registration, &player, &state));
    assert(player.style == 0 && lf_npad_read(&player, samples, 1) == 1);
    assert(!samples[0].attributes && !samples[0].buttons && !samples[0].sticks[1]);
    state.connected = true;
    for (unsigned i = 0; i < 40; i++) {
        state.buttons = i;
        assert(lf_npad_publish(&registration, &player, &state));
    }
    assert(player.style == LF_NPAD_FULLKEY && player.ring.count == LF_NPAD_HISTORY);
    assert(player.ring.tail == 43 % LF_NPAD_SLOTS);
    assert(lf_npad_read(&player, samples, LF_NPAD_HISTORY) == LF_NPAD_HISTORY);
    for (unsigned i = 0; i < LF_NPAD_HISTORY; i++) {
        assert(samples[i].sampling_number == 43 - i);
        assert(samples[i].buttons == 39 - i);
    }
    assert(player.ring.entries[player.ring.tail].sequence == 43);
    assert(!lf_npad_publish(&registration, NULL, &state));
    registration = (LfNpadRegistration){0};
    assert(!lf_npad_publish(&registration, &player, &state));
    assert(player.ring.entries[player.ring.tail].sequence == 43);
}
