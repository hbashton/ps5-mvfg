/*
 * Console probe for native x86-64 guest execution with a trapped Linux syscall.
 * The guest fragment runs directly on the PS5 CPU; its Linux write syscall is
 * rewritten to INT3 and serviced by this process. This is only a substrate
 * probe, not a Linux ELF loader or a Soloist runtime.
 *
 * The direct-memory and signal-context approach is independently implemented
 * from the public PS5 research in Kanfium/Warp at commit
 * 134573bc94e6986724996739477803d212ec5183.
 */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end,
                                  size_t length, size_t alignment, int memory_type,
                                  int64_t *physical_start);
int sceKernelMapDirectMemory(void **address, size_t length, int protection,
                             int flags, int64_t physical_start, size_t alignment);
int sceKernelReleaseDirectMemory(int64_t physical_start, size_t length);
int sceKernelMunmap(void *address, size_t length);
int sceKernelMprotect(const void *address, size_t length, int protection);

#define PROBE_LOG "/data/gta6-fm/native-x86-probe.log"
#define GUEST_RAM_SIZE (64u * 1024u * 1024u)
#define EXEC_CACHE_SIZE (64u * 1024u * 1024u)
#define DIRECT_ALIGNMENT 0x10000u
#define DIRECT_MEMORY_TYPE_CPU 12
#define KERNEL_PROT_RW 0x03
#define KERNEL_PROT_RWX 0x07
#define GUEST_MESSAGE_OFFSET 0x100u
#define GUEST_CODE_OFFSET 0x1000u
#define LINUX_X86_64_SYS_WRITE 1u
#define CAPTURE_CAPACITY 512u

/* PS5 ucontext layout verified by Warp's stage-0 and syscall probes. */
#define PS5_CTX_RIP_WORD (0xe0u / sizeof(uint64_t))
#define PS5_CTX_REG_WORD 9u
enum { REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9, REG_RAX };

static uint8_t alternate_stack[64u * 1024u] __attribute__((aligned(16)));
static volatile sig_atomic_t captured[CAPTURE_CAPACITY];
static uint8_t *guest_ram;
static size_t guest_ram_size;
static uintptr_t syscall_trap_ip;
static uintptr_t syscall_resume_ip;
static volatile sig_atomic_t syscall_count;
static volatile sig_atomic_t unexpected_trap;
static volatile sig_atomic_t guest_write_bytes;
static volatile sig_atomic_t captured_bytes;

static void trap_handler(int signal_number, siginfo_t *info, void *context)
{
    uint64_t *words = (uint64_t *)context;
    uint64_t *registers;
    uint64_t guest_address;
    uint64_t length;
    uintptr_t base;

    (void)info;
    if (!words || signal_number != SIGTRAP) {
        unexpected_trap = 1;
        return;
    }
    registers = &words[PS5_CTX_REG_WORD];
    if (words[PS5_CTX_RIP_WORD] != syscall_trap_ip + 1u) {
        /* Record an unrelated INT3; the saved RIP already points past it. */
        unexpected_trap = 1;
        return;
    }

    syscall_count++;
    if (registers[REG_RAX] != LINUX_X86_64_SYS_WRITE ||
        registers[REG_RDI] != 1u) {
        registers[REG_RAX] = (uint64_t)-(int64_t)ENOSYS;
        words[PS5_CTX_RIP_WORD] = syscall_resume_ip;
        return;
    }

    guest_address = registers[REG_RSI];
    length = registers[REG_RDX];
    base = (uintptr_t)guest_ram;
    if (guest_address < base || guest_address - base > guest_ram_size ||
        length > guest_ram_size - (size_t)(guest_address - base)) {
        registers[REG_RAX] = (uint64_t)-(int64_t)EFAULT;
    } else if (length > CAPTURE_CAPACITY - 1u) {
        registers[REG_RAX] = (uint64_t)-(int64_t)EINVAL;
    } else {
        const uint8_t *source = (const uint8_t *)(uintptr_t)guest_address;
        size_t i;

        for (i = 0; i < (size_t)length; ++i) {
            captured[i] = (sig_atomic_t)source[i];
        }
        captured[i] = 0;
        captured_bytes = (sig_atomic_t)i;
        guest_write_bytes = (sig_atomic_t)i;
        registers[REG_RAX] = length;
    }
    words[PS5_CTX_RIP_WORD] = syscall_resume_ip;
}

static int install_trap_handler(void)
{
    stack_t stack;
    struct sigaction action;

    memset(&stack, 0, sizeof(stack));
    stack.ss_sp = alternate_stack;
    stack.ss_size = sizeof(alternate_stack);
    if (sigaltstack(&stack, NULL) != 0) {
        return -1;
    }
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = trap_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGTRAP, &action, NULL);
}

int main(void)
{
    static const char message[] = "PS5 native x86 guest write syscall probe passed\n";
    uint8_t guest_code[] = {
        0x48, 0x89, 0xFE,                         /* mov rsi, rdi */
        0x48, 0x81, 0xC6, 0x00, 0x01, 0x00, 0x00, /* add rsi, 0x100 */
        0xB8, 0x01, 0x00, 0x00, 0x00,             /* mov eax, write */
        0xBF, 0x01, 0x00, 0x00, 0x00,             /* mov edi, stdout */
        0xBA, 0x00, 0x00, 0x00, 0x00,             /* mov edx, length */
        0x0F, 0x05,                               /* syscall: rewritten below */
        0xC3                                      /* ret */
    };
    const size_t message_length = sizeof(message) - 1u;
    const size_t allocation_size = GUEST_RAM_SIZE + EXEC_CACHE_SIZE;
    FILE *log_file = NULL;
    char captured_output[CAPTURE_CAPACITY];
    int64_t physical_start = -1;
    void *mapping = (void *)0x1000000000ULL;
    int result = 1;
    int rc;
    int patched = 0;
    size_t i;

    (void)mkdir("/data/gta6-fm", 0700);
    log_file = fopen(PROBE_LOG, "w");
    if (!log_file) {
        return 2;
    }

    if (GUEST_RAM_SIZE < GUEST_MESSAGE_OFFSET + message_length ||
        GUEST_RAM_SIZE < GUEST_CODE_OFFSET + sizeof(guest_code)) {
        fprintf(log_file, "FAIL: invalid probe sizes\n");
        goto done;
    }
    rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                       allocation_size, DIRECT_ALIGNMENT,
                                       DIRECT_MEMORY_TYPE_CPU, &physical_start);
    if (rc != 0) {
        fprintf(log_file, "FAIL: direct-memory allocation rc=%d\n", rc);
        goto done;
    }
    rc = sceKernelMapDirectMemory(&mapping, allocation_size, KERNEL_PROT_RW,
                                  0, physical_start, DIRECT_ALIGNMENT);
    if (rc != 0) {
        mapping = (void *)0x1100000000ULL;
        rc = sceKernelMapDirectMemory(&mapping, allocation_size, KERNEL_PROT_RW,
                                      0, physical_start, DIRECT_ALIGNMENT);
    }
    if (rc != 0) {
        fprintf(log_file, "FAIL: direct-memory map rc=%d\n", rc);
        goto release_memory;
    }
    rc = sceKernelMprotect(mapping, allocation_size, KERNEL_PROT_RWX);
    if (rc != 0) {
        fprintf(log_file, "FAIL: executable-memory protection rc=%d\n", rc);
        goto unmap_memory;
    }

    guest_ram = (uint8_t *)mapping;
    guest_ram_size = GUEST_RAM_SIZE;
    memcpy(guest_ram + GUEST_MESSAGE_OFFSET, message, message_length);
    guest_code[21] = (uint8_t)(message_length & 0xffu);
    guest_code[22] = (uint8_t)((message_length >> 8) & 0xffu);
    guest_code[23] = (uint8_t)((message_length >> 16) & 0xffu);
    guest_code[24] = (uint8_t)((message_length >> 24) & 0xffu);
    for (i = 0; i + 1u < sizeof(guest_code); ++i) {
        if (guest_code[i] == 0x0fu && guest_code[i + 1u] == 0x05u) {
            guest_code[i] = 0xccu; /* int3 */
            guest_code[i + 1u] = 0x90u; /* nop */
            syscall_trap_ip = (uintptr_t)(guest_ram + GUEST_CODE_OFFSET + i);
            syscall_resume_ip = syscall_trap_ip + 2u;
            patched++;
        }
    }
    if (patched != 1 || install_trap_handler() != 0) {
        fprintf(log_file, "FAIL: syscall patch count=%d or SIGTRAP setup failed\n", patched);
        goto unmap_memory;
    }
    memcpy(guest_ram + GUEST_CODE_OFFSET, guest_code, sizeof(guest_code));
    __builtin___clear_cache((char *)guest_ram + GUEST_CODE_OFFSET,
                            (char *)guest_ram + GUEST_CODE_OFFSET + sizeof(guest_code));

    /* This function pointer enters the generated x86-64 bytes directly. */
    {
        typedef uint64_t (*guest_entry_t)(void *);
        guest_entry_t entry = (guest_entry_t)(void *)(guest_ram + GUEST_CODE_OFFSET);
        uint64_t returned = entry(guest_ram);
        size_t captured_length = (size_t)captured_bytes;
        for (i = 0; i < captured_length && i < sizeof(captured_output) - 1u; ++i) {
            captured_output[i] = (char)captured[i];
        }
        captured_output[i] = '\0';
        bool pass = !unexpected_trap && syscall_count == 1 &&
                    guest_write_bytes == (sig_atomic_t)message_length &&
                    captured_bytes == (sig_atomic_t)message_length &&
                    returned == message_length &&
                    memcmp(captured_output, message, message_length) == 0;
        fprintf(log_file, "%s\n", pass ? "PASS: native x86 execution and Linux write trap"
                                      : "FAIL: native execution or syscall trap mismatch");
        fprintf(log_file, "syscalls=%d unexpected_trap=%d bytes=%d returned=%llu\n",
                (int)syscall_count, (int)unexpected_trap, (int)captured_bytes,
                (unsigned long long)returned);
        fprintf(log_file, "captured=%s", captured_output);
        result = pass ? 0 : 1;
    }

unmap_memory:
    (void)sceKernelMunmap(mapping, allocation_size);
release_memory:
    if (physical_start >= 0) {
        (void)sceKernelReleaseDirectMemory(physical_start, allocation_size);
    }
done:
    if (log_file) {
        fclose(log_file);
    }
    return result;
}
