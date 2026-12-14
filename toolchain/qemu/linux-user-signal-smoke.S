/* Static Linux x86_64 guest for QEMU's FreeBSD signal delivery probe. */
.section .text
.global _start
.type _start,@function
_start:
    mov $13, %eax             /* rt_sigaction */
    mov $4, %edi              /* SIGILL */
    lea sigill_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    cmp $-4095, %rax
    jae fail
    ud2

resume_after_signal:
    cmpb $4, handler_seen(%rip)
    jne fail
    mov $60, %eax
    xor %edi, %edi
    syscall

sigill_handler:
    mov %dil, handler_seen(%rip)
    /* Skip the faulting UD2 so rt_sigreturn resumes at the success check. */
    lea resume_after_signal(%rip), %rax
    mov %rax, 168(%rdx)       /* x86_64 ucontext.uc_mcontext.gregs[REG_RIP] */
    ret

sigill_restorer:
    mov $15, %eax              /* rt_sigreturn */
    syscall
    ud2

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .data
.align 8
sigill_action:
    .quad sigill_handler
    .quad 0x04000004            /* SA_RESTORER | SA_SIGINFO */
    .quad sigill_restorer
    .quad 0

.section .bss
.align 4
handler_seen:
    .skip 1
