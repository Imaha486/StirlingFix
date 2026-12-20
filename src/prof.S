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

/* UTF-8 mode: replacement switch cases running inside Stirling's own stack frames */
.globl _u8_copy_case
_u8_copy_case:                      /* in 0x45FECB: [ebp+0xc]=bytes [ebp+0x10]=count [ebp+0x14]=CString*, result -> [ebp-0xc] */
    push dword ptr [ebp+0x14]
    push dword ptr [ebp+0x10]
    push dword ptr [ebp+0xc]
    call _u8_copy_c
    add esp,12
    mov dword ptr [ebp-0xc],eax
    mov eax,0x4600d5
    jmp eax
.globl _u8_search_case
_u8_search_case:                    /* in 0x4600F6: [ebp+0xc]=text [ebp+0x10]=length [ebp+0x14]=out [ebp+0x18]=out size, result -> [ebp-4] */
    push dword ptr [ebp+0x18]
    push dword ptr [ebp+0x14]
    push dword ptr [ebp+0x10]
    push dword ptr [ebp+0xc]
    call _u8_search_c
    add esp,16
    mov dword ptr [ebp-4],eax
    mov eax,0x460260
    jmp eax
.globl _u8_input_case
_u8_input_case:                     /* in 0x445EF5: [ebp+8]=DWORD* char, bytes -> [ebp-8], count -> [ebp-4] */
    lea eax,[ebp-8]
    push eax
    push dword ptr [ebp+8]
    call _u8_input_c
    add esp,8
    mov dword ptr [ebp-4],eax
    mov eax,0x446144
    jmp eax
