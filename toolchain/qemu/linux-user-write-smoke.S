/* Static Linux x86_64 guest for QEMU's FreeBSD guest-buffer write probe. */
.section .text
.global _start
.type _start,@function
_start:
    mov $1, %eax              /* write */
    mov $1, %edi              /* stdout */
    lea success(%rip), %rsi
    mov $success_len, %edx
    syscall
    cmp $success_len, %rax
    jne write_failed
    mov $60, %eax             /* exit */
    xor %edi, %edi
    syscall

write_failed:
    /* Keep the failing errno visible to CI without relying on write again. */
    test %rax, %rax
    jns short_write
    neg %eax
    add $128, %eax            /* exit = 128 + Linux errno */
    mov %eax, %edi
    jmp exit_guest

short_write:
    mov $200, %edi

exit_guest:
    mov $60, %eax
    syscall

.section .rodata
success:
    .ascii "qemu-linux-user-write-smoke-ok\n"
success_len = . - success
