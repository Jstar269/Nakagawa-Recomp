import sys
root=sys.argv[1]
p=root+'/tests/native/hle_thread_selftest.c'
s=open(p).read()
anchor="/* A waiter that, once its first allocate returns, allocates from the same pool again. */\n"
test=r'''/* Audit 2026-11-25: sceGeUnsetCallback of an id outside the 16-entry table returned 0. uofw
 * src/kd/ge/ge.c sceGeUnsetCallback refuses cbId < 0 or >= 16 with SCE_ERROR_INVALID_ID
 * (0x80000100) before it touches the table, and clears an in-range id whether or not it is set
 * (returning 0). */
static void test_ge_unset_callback_out_of_range(void) {
    reset_fixture();
    sr_hle_init();
    char msg[160];
    static const uint32_t bad[] = {0xFFFFFFFFu, 16u, 17u, 0x80000000u};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CpuState cpu;
        memset(&cpu, 0, sizeof cpu);
        cpu.r[4] = bad[i];
        const uint32_t rc = sr_syscall(&cpu, 0x05db22ceu); /* sceGeUnsetCallback */
        snprintf(msg, sizeof msg, "sceGeUnsetCallback(%d) is SCE_ERROR_INVALID_ID 0x80000100 (uofw), "
                 "got 0x%08x", (int)bad[i], rc);
        expect(rc == 0x80000100u, msg);
    }
    CpuState cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.r[4] = 15u;
    expect(sr_syscall(&cpu, 0x05db22ceu) == 0u,
           "sceGeUnsetCallback(15), in range but not set, returns 0 (uofw)");
}

'''
assert anchor in s
s=s.replace(anchor,test+anchor,1)
call="    test_delete_unknown_fpl();\n"
assert call in s
s=s.replace(call,call+"    test_ge_unset_callback_out_of_range();\n",1)
open(p,'w').write(s)
