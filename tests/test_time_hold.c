// Unit test for the held and pending hour in runtime/services/test_warp.c: an hour setting the game cannot accept
// yet stays pending, and a later hold takes it as the current hour.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/control_mem.h"
#include "../runtime/game_sites.h"
#include "../runtime/rt.h"

GameSites g_site;
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

// The game's main module as the code reads it: guest addresses from MAIN_BASE map to this buffer (TimeMgr::calc's
// code and the GameDataMgr singleton's slot); everything else is this process's memory.
static uint8_t guest_main[0x2000];

static void *guest(uint64_t addr, size_t n) {
    if (addr >= MAIN_BASE && addr - MAIN_BASE + n <= sizeof guest_main) return guest_main + (addr - MAIN_BASE);
    return addr < 0x10000 ? NULL : (void *)(uintptr_t)addr;
}
bool control_mem_peek(uint64_t addr, void *buf, size_t n) {
    void *p = guest(addr, n);
    if (!p) return false;
    memcpy(buf, p, n);
    return true;
}
bool control_mem_poke(uint64_t addr, const void *buf, size_t n) {
    void *p = guest(addr, n);
    if (!p) return false;
    memcpy(p, buf, n);
    return true;
}

#include "../runtime/services/test_warp.c"

// Simulated memory: the world manager stores at 0x5c0 the count 1 and at 0x5c8 the pointer to the manager list,
// whose first entry is a TimeMgr of 0x200 bytes with a zero vtable (write_time always fails).
static uint64_t world_mgr_holder;
static uint64_t manager_list_entry;
static uint64_t world_mgr_mem[0x600 / 8];
static uint64_t time_mgr_mem[0x200 / 8];

static void reset_sim(float tod) {
    memset(world_mgr_mem, 0, sizeof world_mgr_mem);
    memset(time_mgr_mem, 0, sizeof time_mgr_mem);
    uint64_t wm = (uint64_t)(uintptr_t)world_mgr_mem;
    uint64_t tm = (uint64_t)(uintptr_t)time_mgr_mem;
    uint32_t count = 1;
    uint64_t list = (uint64_t)(uintptr_t)&manager_list_entry;
    world_mgr_holder = wm;
    manager_list_entry = tm;
    control_mem_poke(wm + 0x5c0, &count, sizeof count);
    control_mem_poke(wm + 0x5c8, &list, sizeof list);
    control_mem_poke(tm + 0xb8, &tod, sizeof tod);
    g_site.world_mgr = (uint64_t)(uintptr_t)&world_mgr_holder;
    held_tod = -2;
    pending_tod = -1;
    frozen_manager = 0;
}

static void reset_between_tests(float tod) {
    reset_sim(tod);
    assert(control_mem_peek((uint64_t)(uintptr_t)time_mgr_mem + 0xb8, &tod, sizeof tod));
}

static void test_freeze_after_failed_set_holds_requested(void) {
    reset_between_tests(78.75f);
    test_warp_set_hour(10);
    test_warp_hold_hour(test_warp_hour(NULL));
    bool held = false;
    assert(test_warp_hour(&held) == 10.0f);
    assert(held);
}

static void test_held_failed_set_survives_frames(void) {
    reset_between_tests(0.0f);
    test_warp_hold_hour(7);
    assert(pending_tod == 105.0f);
    test_warp_set_hour(10);
    for (int i = 0; i < 5; i++) test_warp_frame(0);
    assert(pending_tod == 150.0f);
}

static void test_hour_without_world(void) {
    reset_between_tests(0.0f);
    g_site.world_mgr = 0;
    assert(test_warp_hour(NULL) == -1.0f);
    test_warp_set_hour(10);
    assert(pending_tod == 150.0f);
}

// WM_Time in game data, as write_time finds it: TimeMgr's vtable slot 0x30 (calc) loads the GameDataMgr singleton
// with ADRP/ADD/LDR/CBNZ; the manager's two flag buffers each hold one float flag (getter: ldr s0, [x0, #0x18]; ret)
// named WM_Time. TimeMgr+0xd4 is the flag's handle: 0 lets write_time write, UINT32_MAX makes it fail.
static uint64_t tm_vtable[8], gdm[0xc00 / 8], gd_holder[2], gd_data[2][8], gd_array[2], flag_vtable[0x90 / 8];
static uint64_t wm_time[2][4];
static const uint32_t float_getter[2] = {0xbd401800, 0xd65f03c0};

static void sim_game_data(void) {
    static const uint32_t calc[4] = {0xb0000008, 0x91000108, 0xf9400114, 0xb5000014};  // site = MAIN_BASE + 0x1000
    memcpy(guest_main + 0x100, calc, sizeof calc);
    uint64_t mgr = (uint64_t)(uintptr_t)gdm;
    memcpy(guest_main + 0x1000, &mgr, sizeof mgr);
    g_site.main_data = MAIN_BASE + 0x1000;
    g_site.main_end = MAIN_BASE + sizeof guest_main;
    tm_vtable[0x30 / 8] = MAIN_BASE + 0x100;
    time_mgr_mem[0] = (uint64_t)(uintptr_t)tm_vtable;
    flag_vtable[0x88 / 8] = (uint64_t)(uintptr_t)float_getter;
    uint32_t hash = crc32_of("WM_Time");
    for (int b = 0; b < 2; b++) {
        gdm[0xbd8 / 8 + b] = (uint64_t)(uintptr_t)&gd_holder[b];
        gd_holder[b] = (uint64_t)(uintptr_t)gd_data[b];
        gd_data[b][(0x20 + 8) / 8] = 1;  // the float flags' count
        gd_data[b][(0x20 + 0x10) / 8] = (uint64_t)(uintptr_t)&gd_array[b];
        gd_array[b] = (uint64_t)(uintptr_t)wm_time[b];
        wm_time[b][0] = (uint64_t)(uintptr_t)flag_vtable;
        memcpy((uint8_t *)wm_time[b] + 0x1c, &hash, sizeof hash);
    }
}

static void set_handle(uint32_t handle) {
    control_mem_poke((uint64_t)(uintptr_t)time_mgr_mem + 0xd4, &handle, sizeof handle);
}

static float sim_clock(void) {
    float tod;
    memcpy(&tod, (uint8_t *)time_mgr_mem + 0xb8, sizeof tod);
    return tod;
}

static void test_held_set_written_when_possible(void) {
    reset_between_tests(78.75f);
    sim_game_data();
    set_handle(0);
    test_warp_hold_hour(7);
    assert(frozen_manager != 0 && sim_clock() == 105.0f && pending_tod == -1);
    set_handle(UINT32_MAX);
    test_warp_set_hour(10);
    assert(pending_tod == 150.0f && sim_clock() == 105.0f);
    test_warp_frame(0);
    assert(pending_tod == 150.0f && sim_clock() == 105.0f);
    set_handle(0);
    test_warp_frame(0);
    float flag;
    memcpy(&flag, (uint8_t *)wm_time[1] + 0x18, sizeof flag);
    assert(sim_clock() == 150.0f && flag == 150.0f && pending_tod == -1);
    bool held = false;
    assert(test_warp_hour(&held) == 10.0f && held);
}

static void test_clock_is_the_game_clock(void) {
    reset_between_tests(78.75f);
    test_warp_hold_hour(10);
    assert(test_warp_hour(NULL) == 10.0f);
    assert(test_warp_clock() == 5.25f);
    g_site.world_mgr = 0;
    assert(test_warp_clock() == -1.0f);
}

int main(void) {
    unsetenv("SAVAGEWIND_TEST_TIME");
    test_freeze_after_failed_set_holds_requested();
    test_held_failed_set_survives_frames();
    test_hour_without_world();
    test_held_set_written_when_possible();
    test_clock_is_the_game_clock();
    printf("test_time_hold: OK\n");
    return 0;
}
