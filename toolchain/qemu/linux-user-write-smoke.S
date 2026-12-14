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
    jne fail
    mov $60, %eax             /* exit */
    xor %edi, %edi
    syscall

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .rodata
success:
    .ascii "qemu-linux-user-write-smoke-ok\n"
success_len = . - success
