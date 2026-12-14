/* Minimal static Linux x86_64 guest for QEMU's FreeBSD linux-user probe. */
.section .text
.global _start
.type _start,@function
_start:
    /* Private anonymous 4 KiB mapping. */
    mov $9, %eax
    xor %edi, %edi
    mov $4096, %esi
    mov $3, %edx
    mov $0x22, %r10d
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %rax, %r12
    movb $0x5a, (%r12)

    /* Guest advice numbers must stay Linux values on a FreeBSD host. */
    mov $28, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $8, %edx             /* MADV_FREE */
    syscall
    cmp $-4095, %rax
    jae fail
    mov $28, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $16, %edx            /* MADV_DONTDUMP */
    syscall
    cmp $-4095, %rax
    jae fail
    mov $28, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $17, %edx            /* MADV_DODUMP */
    syscall
    cmp $-4095, %rax
    jae fail
    mov $28, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $18, %edx            /* Unsupported MADV_WIPEONFORK -> EINVAL. */
    syscall
    cmp $-22, %rax
    jne fail

    /* Grow, preserving the original byte and zeroing the new page. */
    mov $25, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $8192, %edx
    mov $1, %r10d
    xor %r8d, %r8d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %rax, %r12
    cmpb $0x5a, (%r12)
    jne fail
    cmpb $0, 4096(%r12)
    jne fail

    /* Shrink in place. */
    mov $25, %eax
    mov %r12, %rdi
    mov $8192, %esi
    mov $4096, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %rax, %r12
    cmpb $0x5a, (%r12)
    jne fail

    /* Prepare a destination, then move with MREMAP_MAYMOVE|MREMAP_FIXED. */
    mov $9, %eax
    xor %edi, %edi
    mov $4096, %esi
    mov $3, %edx
    mov $0x22, %r10d
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %rax, %r13
    movb $0x11, (%r13)

    mov $25, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $4096, %edx
    mov $3, %r10d
    mov %r13, %r8
    syscall
    cmp $-4095, %rax
    jae fail
    cmp %r13, %rax
    jne fail
    cmpb $0x5a, (%r13)
    jne fail

    /* Exercise FreeBSD host context translation through a guest SIGILL. */
    mov $13, %eax
    mov $4, %edi
    lea sigill_action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    cmp $-4095, %rax
    jae fail
    ud2

sigill_handler:
    cmp $4, %edi
    jne bad_signal
    mov $1, %eax
    mov $2, %edi
    lea handler_marker(%rip), %rsi
    mov $handler_marker_len, %edx
    syscall
    mov $1, %eax
    mov $1, %edi
    lea success(%rip), %rsi
    mov $success_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

bad_signal:
    mov $60, %eax
    mov $2, %edi
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

sigill_restorer:
    mov $15, %eax
    syscall
    ud2

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .rodata
success:
    .ascii "qemu-linux-user-smoke-ok\n"
success_len = . - success
handler_marker:
    .ascii "signal-handler-entered\n"
handler_marker_len = . - handler_marker

.section .data
.align 8
sigill_action:
    .quad sigill_handler
    .quad 0x04000000         /* SA_RESTORER */
    .quad sigill_restorer
    .quad 0
