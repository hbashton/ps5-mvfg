/* Static Linux x86_64 guest for QEMU's FreeBSD mmap/mremap probe. */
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

    mov $1, %eax
    mov $1, %edi
    lea success(%rip), %rsi
    mov $success_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .rodata
success:
    .ascii "qemu-linux-user-memory-smoke-ok\n"
success_len = . - success
