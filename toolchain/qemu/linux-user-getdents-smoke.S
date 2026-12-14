/* Static Linux x86_64 guest for FreeBSD host dirent translation. */
.section .text
.global _start
.type _start,@function
_start:
    /* Linux getrandom must use the PS5 SDK's native secure RNG adapter. */
    mov $318, %eax             /* getrandom */
    lea random_buffer(%rip), %rdi
    mov $16, %esi
    xor %edx, %edx             /* flags = 0 */
    syscall
    cmp $16, %rax
    jne fail

    /* Open the current directory and exercise a one-entry Linux buffer. */
    mov $257, %eax             /* openat */
    mov $-100, %edi            /* AT_FDCWD */
    lea dot_path(%rip), %rsi
    mov $0x90000, %edx         /* O_DIRECTORY | O_CLOEXEC */
    xor %r10d, %r10d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %eax, %r12d

    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $24, %edx
    syscall
    cmp $24, %rax
    jne fail
    cmpw $24, 16(%rsi)         /* one x86_64 Linux dirent64 record */
    jne fail
    cmpb $'.', 19(%rsi)
    jne fail
    cmpb $0, 20(%rsi)
    jne fail

    /* The native block read leaves entries queued; dup shares that queue. */
    mov $32, %eax              /* dup */
    mov %r12d, %edi
    syscall
    cmp $-4095, %rax
    jae fail
    mov %r12d, %r14d
    mov %eax, %r12d
    mov $3, %eax               /* close */
    mov %r14d, %edi
    syscall

    /* The duplicate must continue with '..', even after closing the original. */
    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $24, %edx
    syscall
    cmp $24, %rax
    jne fail
    cmpw $24, 16(%rsi)
    jne fail
    cmpb $'.', 19(%rsi)
    jne fail
    cmpb $'.', 20(%rsi)
    jne fail
    cmpb $0, 21(%rsi)
    jne fail

    /* Seeking invalidates the queued remainder and starts enumeration anew. */
    mov $8, %eax               /* lseek */
    mov %r12d, %edi
    xor %esi, %esi
    xor %edx, %edx             /* SEEK_SET */
    syscall
    test %rax, %rax
    jne fail
    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $24, %edx
    syscall
    cmp $24, %rax
    jne fail
    cmpb $'.', 19(%rsi)
    jne fail
    cmpb $0, 20(%rsi)
    jne fail

    /* Forked guest processes must drain one shared cached native block. */
    mov $57, %eax              /* fork */
    syscall
    test %rax, %rax
    jz .fork_child
    cmp $-4095, %rax
    jae fail
    mov %eax, %r13d
    mov $61, %eax              /* wait4 */
    mov %r13d, %edi
    lea wait_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    syscall
    cmp %r13d, %eax
    jne fail
    cmpl $0, wait_status(%rip)
    jne fail

    /* Parent resumes after child's '..'; a copied cache would repeat it. */
    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $32768, %edx
    syscall
    cmp $24, %rax
    jb fail
    cmpb $'.', 19(%rsi)
    jne .fork_parent_ok
    cmpb $0, 20(%rsi)
    je fail
    cmpb $'.', 20(%rsi)
    jne .fork_parent_ok
    cmpb $0, 21(%rsi)
    je fail
.fork_parent_ok:
    jmp .fork_test_done

.fork_child:
    /* A nested fork must not overwrite the outer fork's cache handshake. */
    mov $57, %eax              /* fork */
    syscall
    test %rax, %rax
    jz .nested_fork_child
    cmp $-4095, %rax
    jae fail
    mov %eax, %r15d
    mov $61, %eax              /* wait4 */
    mov %r15d, %edi
    lea wait_status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    syscall
    cmp %r15d, %eax
    jne fail
    cmpl $0, wait_status(%rip)
    jne fail
    jmp .nested_fork_done

.nested_fork_child:
    mov $60, %eax              /* exit */
    xor %edi, %edi
    syscall

.nested_fork_done:
    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $24, %edx
    syscall
    cmp $24, %rax
    jne fail
    cmpb $'.', 19(%rsi)
    jne fail
    cmpb $'.', 20(%rsi)
    jne fail
    cmpb $0, 21(%rsi)
    jne fail
    mov $60, %eax              /* exit */
    xor %edi, %edi
    syscall

.fork_test_done:

    mov $3, %eax               /* close */
    mov %r12d, %edi
    syscall

    /* Reopen for the large-buffer and legacy-dirent cases. */
    mov $257, %eax             /* openat */
    mov $-100, %edi
    lea dot_path(%rip), %rsi
    mov $0x90000, %edx
    xor %r10d, %r10d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %eax, %r12d

    mov $217, %eax             /* getdents64 */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $32768, %edx
    syscall
    cmp $20, %rax
    jb fail
    mov %rax, %r13
    movzwq 16(%rsi), %rcx      /* d_reclen */
    cmp $20, %rcx
    jb fail
    cmp %r13, %rcx
    ja fail
    lea 19(%rsi), %rdi         /* d_name */
    mov %rcx, %r14
    sub $19, %r14
    xor %eax, %eax
    mov %r14, %rcx
    cld
    repne scasb
    jne fail

    mov $3, %eax               /* close */
    mov %r12d, %edi
    syscall

    /* Open again so the legacy dirent layout also sees a nonempty directory. */
    mov $257, %eax             /* openat */
    mov $-100, %edi
    lea dot_path(%rip), %rsi
    mov $0x90000, %edx
    xor %r10d, %r10d
    syscall
    cmp $-4095, %rax
    jae fail
    mov %eax, %r12d

    mov $78, %eax              /* legacy getdents */
    mov %r12d, %edi
    lea dir_buffer(%rip), %rsi
    mov $32768, %edx
    syscall
    cmp $20, %rax
    jb fail
    mov %rax, %r13
    movzwq 16(%rsi), %rcx      /* d_reclen */
    cmp $20, %rcx
    jb fail
    cmp %r13, %rcx
    ja fail
    lea 18(%rsi), %rdi         /* d_name */
    mov %rcx, %r14
    sub $19, %r14              /* exclude trailing d_type byte */
    xor %eax, %eax
    mov %r14, %rcx
    cld
    repne scasb
    jne fail

    mov $3, %eax               /* close */
    mov %r12d, %edi
    syscall

    mov $1, %eax               /* write */
    mov $1, %edi
    lea success_text(%rip), %rsi
    mov $success_len, %edx
    syscall
    cmp $success_len, %rax
    jne fail
    mov $60, %eax              /* exit */
    xor %edi, %edi
    syscall

fail:
    mov $60, %eax
    mov $1, %edi
    syscall

.section .rodata
dot_path:
    .asciz "."
success_text:
    .ascii "qemu-linux-user-getdents-ok"
success_len = . - success_text

.section .bss
.balign 16
dir_buffer:
    .skip 32768
random_buffer:
    .skip 16
wait_status:
    .skip 4
