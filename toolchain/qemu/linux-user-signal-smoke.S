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
    mov $1, %eax
    mov $1, %edi
    lea success(%rip), %rsi
    mov $success_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

sigill_handler:
    mov %dil, handler_seen(%rip)
    ret

sigill_restorer:
    mov $15, %eax              /* rt_sigreturn */
    syscall
    ud2

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .rodata
success:
    .ascii "qemu-linux-user-signal-smoke-ok\n"
success_len = . - success

.section .data
.align 8
sigill_action:
    .quad sigill_handler
    .quad 0x04000000            /* SA_RESTORER */
    .quad sigill_restorer
    .quad 0

.section .bss
.align 4
handler_seen:
    .skip 1
