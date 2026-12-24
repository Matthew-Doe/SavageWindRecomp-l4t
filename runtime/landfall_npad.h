#pragma once

#include <stddef.h>
#include <stdatomic.h>
#include "joycon.h"

// libnx v4.12.0 hid.h: HidSharedMemory.npad, HidNpadInternalState.full_key_lifo,
// HidNpadCommonLifo and HidNpadCommonStateAtomicStorage.
enum {
    LF_NPAD_PLAYER_ONE = 0x9a00,
    LF_NPAD_FULLKEY = 1,
    LF_NPAD_CONNECTED = 1,
    LF_NPAD_SLOTS = 17,
    LF_NPAD_HISTORY = LF_NPAD_SLOTS - 1,
    LF_NPAD_MAX_IDS = 10,
};

typedef struct {
    uint64_t sampling_number, buttons;
    int32_t sticks[4];
    uint32_t attributes, reserved;
} LfNpadState;

typedef struct {
    _Atomic uint64_t sequence;
    LfNpadState state;
} LfNpadEntry;

typedef struct {
    uint64_t unused, capacity;
    _Atomic uint64_t tail, count;
    LfNpadEntry entries[LF_NPAD_SLOTS];
} LfNpadRing;

typedef struct {
    _Atomic uint32_t style;
    uint8_t metadata[36];
    LfNpadRing ring;
} LfNpadPlayer;

typedef struct {
    bool active;
    uint16_t ids;
    uint32_t styles;
} LfNpadRegistration;

_Static_assert(sizeof(LfNpadState) == 0x28, "Npad common state");
_Static_assert(offsetof(LfNpadEntry, state) == 8, "Npad atomic storage");
_Static_assert(offsetof(LfNpadRing, entries) == 0x20, "Npad ring header");
_Static_assert(sizeof(LfNpadRing) == 0x350, "Npad ring size");
_Static_assert(offsetof(LfNpadPlayer, ring) == 0x28, "FullKey ring offset");

static inline bool lf_npad_set_ids(LfNpadRegistration *registration, const uint32_t *ids,
                                   size_t count) {
    uint16_t mask = 0;
    if (!count || count > LF_NPAD_MAX_IDS) return false;
    for (size_t i = 0; i < count; i++) {
        unsigned id = ids[i];
        if (id == 0x10) id = 8;
        else if (id == 0x20) id = 9;
        else if (id > 7) return false;
        mask |= 1u << id;
    }
    registration->ids = mask;
    return true;
}

static inline bool lf_npad_enabled(const LfNpadRegistration *registration) {
    return registration->active && (registration->ids & 1) &&
           (registration->styles & LF_NPAD_FULLKEY);
}

// Host writers and HLE readers hold the kernel lock. Guest readers use the
// libnx hid.c _hidGetStates protocol: acquire count/tail, then check the outer
// sequence around the copy. Keep one spare slot outside the advertised history.
static inline bool lf_npad_publish(const LfNpadRegistration *registration,
                                   LfNpadPlayer *player, const struct joycon_state *input) {
    if (!player) return false;
    if (!lf_npad_enabled(registration)) {
        atomic_store_explicit(&player->style, 0, memory_order_release);
        return false;
    }

    LfNpadRing *ring = &player->ring;
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    uint64_t count = atomic_load_explicit(&ring->count, memory_order_relaxed);
    uint64_t next = (tail + 1) % LF_NPAD_SLOTS;
    uint64_t sampling_number = ring->entries[tail].state.sampling_number + 1;
    LfNpadState sample = {.sampling_number = sampling_number};
    if (input->connected) {
        sample.buttons = input->buttons;
        memcpy(sample.sticks, input->sticks, sizeof sample.sticks);
        // Match fill_state's threshold for HidNpadButton_Stick{L,R}{Left,Up,Right,Down}.
        static const unsigned negative_bits[] = {16, 19, 20, 23};
        static const unsigned positive_bits[] = {18, 17, 22, 21};
        for (unsigned i = 0; i < 4; i++) {
            if (input->sticks[i] < -16000) sample.buttons |= 1ull << negative_bits[i];
            if (input->sticks[i] > 16000) sample.buttons |= 1ull << positive_bits[i];
        }
        sample.attributes = LF_NPAD_CONNECTED;
    }
    LfNpadEntry *entry = &ring->entries[next];
    atomic_exchange_explicit(&entry->sequence, ~sampling_number, memory_order_acq_rel);
    entry->state = sample;
    atomic_store_explicit(&entry->sequence, sampling_number, memory_order_release);
    ring->capacity = LF_NPAD_SLOTS;
    atomic_store_explicit(&ring->tail, next, memory_order_release);
    if (count < LF_NPAD_HISTORY)
        atomic_store_explicit(&ring->count, count + 1, memory_order_release);
    atomic_store_explicit(&player->style, input->connected ? LF_NPAD_FULLKEY : 0,
                          memory_order_release);
    return true;
}

static inline size_t lf_npad_read(const LfNpadPlayer *player, void *output, size_t limit) {
    const LfNpadRing *ring = &player->ring;
    uint64_t count = atomic_load_explicit(&ring->count, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    if (count > limit) count = limit;
    for (uint64_t i = 0; i < count; i++) {
        const LfNpadEntry *entry = &ring->entries[(tail + LF_NPAD_SLOTS - i) % LF_NPAD_SLOTS];
        memcpy((uint8_t *)output + i * sizeof entry->state, &entry->state, sizeof entry->state);
    }
    return count;
}
