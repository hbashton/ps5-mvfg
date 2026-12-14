/* Static Linux x86_64 guest for QEMU's FreeBSD guest-buffer write probe. */
.section .text
.global _start
.type _start,@function
_start:
    mov $1, %eax              /* write */
    mov $1, %edi              /* stdout */
    lea data_text(%rip), %rsi
    mov $data_len, %edx
    syscall
    cmp $data_len, %rax
    jne write_failed

    mov $1, %eax              /* write */
    mov $1, %edi              /* stdout */
    lea readonly_text(%rip), %rsi
    mov $readonly_len, %edx
    syscall
    cmp $readonly_len, %rax
    jne write_failed

    mov $60, %eax             /* exit */
    xor %edi, %edi
    syscall

write_failed:
    /* Keep the failing errno visible to CI without relying on write again. */
    test %rax, %rax
    jns short_write
    neg %eax
    cmp $127, %eax
    ja large_errno
    add $128, %eax            /* exit = 128 + Linux errno */
    mov %eax, %edi
    jmp exit_guest

short_write:
    mov $200, %edi
    jmp exit_guest

large_errno:
    mov $255, %edi

exit_guest:
    mov $60, %eax
    syscall

.section .rodata
readonly_text:
    .ascii "ok\n"
readonly_len = . - readonly_text

.section .data
data_text:
    .ascii "qemu-linux-user-data-write-"
data_len = . - data_text
