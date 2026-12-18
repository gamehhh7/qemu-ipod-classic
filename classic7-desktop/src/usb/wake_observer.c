/* Bounded, opt-in debugging. Delegate every exception to the ARM model.
 * Normal launches do not inspect instruction bytes, stack or guest memory. */
#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"
#include "exec/cpu-common.h"
#include "qemu/timer.h"

void __real_arm_cpu_do_interrupt(CPUState *cs);
void __wrap_arm_cpu_do_interrupt(CPUState *cs);

void __wrap_arm_cpu_do_interrupt(CPUState *cs)
{
    static int enabled = -1;
    static unsigned count;
    static unsigned wake_irqs;
    bool panic = false;
    if (enabled < 0) {
        const char *e = getenv("CLASSIC7_WAKE_TRACE");
        enabled =
            g_strcmp0(e, "1") == 0 || (!e && g_strcmp0(getenv("CLASSIC7_DIAGNOSTICS"), "1") == 0);
    }
    if (!enabled) {
        __real_arm_cpu_do_interrupt(cs);
        return;
    }
    if (wake_irqs < 16) {
        CPUARMState *env = &ARM_CPU(cs)->env;
        uint32_t pc = env->regs[15];
        if (pc >= 0x22002d00 && pc < 0x22002f00) {
            fprintf(stderr,
                    "WAKEIRQ n=%u exception=%d pc=%08x cpsr=%08x"
                    " lr=%08x vns=%" PRId64 "\n",
                    ++wake_irqs, cs->exception_index, pc, cpsr_read(env), env->regs[14],
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
    }
    if (cs->exception_index == EXCP_SEMIHOST) {
        CPUARMState *env = &ARM_CPU(cs)->env;
        uint32_t address = env->regs[1];
        uint8_t args[12], text[96] = {0};
        if (env->regs[0] == 5 && !cpu_memory_rw_debug(cs, address, args, sizeof(args), false)) {
            address = ldl_le_p(args + 4);
        }
        if ((env->regs[0] == 4 || env->regs[0] == 5) &&
            !cpu_memory_rw_debug(cs, address, text, sizeof(text) - 1, false)) {
            panic = strstr((char *)text, "CPU_exception_handler") != NULL;
        }
    }
    if (count < 8 &&
        (panic || cs->exception_index == EXCP_DATA_ABORT ||
         cs->exception_index == EXCP_PREFETCH_ABORT || cs->exception_index == EXCP_UDEF)) {
        CPUARMState *env = &ARM_CPU(cs)->env;
        uint8_t code[64], stack[512];
        uint32_t pc = env->regs[15], sp = env->regs[13];
        fprintf(stderr,
                "WAKEFAULT n=%u panic_print=%d exception=%d pc=%08x cpsr=%08x"
                " fsr=%08x va=%" PRIx64 " vns=%" PRId64 "\n",
                ++count, panic, cs->exception_index, pc, cpsr_read(env), env->exception.fsr,
                env->exception.vaddress, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        for (unsigned i = 0; i < 16; i++) {
            fprintf(stderr, "WAKEFAULT reg=%u value=%08x\n", i, env->regs[i]);
        }
        fprintf(stderr, "WAKEFAULT spsr=%08x ifsr=%" PRIx64 " dfsr=%" PRIx64 " far=%" PRIx64 "\n",
                env->spsr, env->cp15.ifsr_ns, env->cp15.dfsr_ns, env->cp15.far_el[1]);
        for (unsigned i = 0; i < 8; i++) {
            fprintf(stderr, "WAKEFAULT bank=%u sp=%08x lr=%08x spsr=%" PRIx64 "\n", i,
                    env->banked_r13[i], env->banked_r14[i], env->banked_spsr[i]);
        }
        if (!cpu_memory_rw_debug(cs, pc & ~3u, code, sizeof(code), false)) {
            fprintf(stderr, "WAKEFAULT code=%08x hex=", pc & ~3u);
            for (unsigned i = 0; i < sizeof(code); i++) {
                fprintf(stderr, "%02x", code[i]);
            }
            fprintf(stderr, "\n");
        }
        if (!cpu_memory_rw_debug(cs, sp, stack, sizeof(stack), false)) {
            fprintf(stderr, "WAKEFAULT stack=%08x hex=", sp);
            for (unsigned i = 0; i < sizeof(stack); i++) {
                fprintf(stderr, "%02x", stack[i]);
            }
            fprintf(stderr, "\n");
        }
        const char *folder = getenv("CLASSIC7_WAKE_DUMP_DIR");
        /* A full dump additionally requires an explicit diagnostic folder.
         * Never overwrite a previous capture, even across different runs. */
        if (folder && g_path_is_absolute(folder) && count == 1) {
            const unsigned bytes = 4 * 1024 * 1024;
            g_autofree char *path = g_build_filename(folder, "runtime-code.bin", NULL);
            int fd = g_open(path, O_CREAT | O_WRONLY | O_EXCL | O_BINARY, 0600);
            if (fd >= 0) {
                g_autofree uint8_t *memory = g_malloc(bytes);
                ssize_t wrote = -1;
                if (!cpu_memory_rw_debug(cs, 0x08000000, memory, bytes, false)) {
                    wrote = qemu_write_full(fd, memory, bytes);
                }
                if (close(fd) != 0 || wrote != bytes) {
                    g_unlink(path);
                    fprintf(stderr, "WAKEFAULT incomplete memory dump\n");
                } else {
                    fprintf(stderr, "WAKEFAULT runtime_code_bytes=%u base=08000000\n", bytes);
                }
            }
        }
    }
    __real_arm_cpu_do_interrupt(cs);
}
