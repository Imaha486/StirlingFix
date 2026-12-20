.intel_syntax noprefix
.text
.globl _prof_common
_prof_common:
    lea eax,[esp+4]
    push eax
    push dword ptr [esp+4]
    call _prof_enter
    add esp,12
    jmp eax
.globl _prof_exit
_prof_exit:
    push eax
    push edx
    lea eax,[esp+8]
    push eax
    call _prof_leave
    add esp,4
    mov ecx,eax
    pop edx
    pop eax
    jmp ecx
