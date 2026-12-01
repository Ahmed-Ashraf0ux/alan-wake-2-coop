; MASM x64 tail-call forwarder stubs for System32\XInput1_4.dll (14 exports)
EXTERN g_real_xinput_fns : QWORD
EXTERN EnsureRealXInputDll : PROC

.code

MAKE_STUB MACRO name, idx
name PROC
    mov rax, qword ptr [g_real_xinput_fns + (idx * 8)]
    test rax, rax
    jnz ready_&idx
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 28h
    call EnsureRealXInputDll
    add rsp, 28h
    pop r9
    pop r8
    pop rdx
    pop rcx
    mov rax, qword ptr [g_real_xinput_fns + (idx * 8)]
ready_&idx:
    jmp rax
name ENDP
ENDM

MAKE_STUB Proxy_XInputGetState,              0
MAKE_STUB Proxy_XInputSetState,              1
MAKE_STUB Proxy_XInputGetCapabilities,       2
MAKE_STUB Proxy_XInputEnable,                3
MAKE_STUB Proxy_XInputGetBatteryInformation, 4
MAKE_STUB Proxy_XInputGetKeystroke,          5
MAKE_STUB Proxy_XInputGetAudioDeviceIds,     6
MAKE_STUB Proxy_XInputOrd100,                7
MAKE_STUB Proxy_XInputOrd101,                8
MAKE_STUB Proxy_XInputOrd102,                9
MAKE_STUB Proxy_XInputOrd103,                10
MAKE_STUB Proxy_XInputOrd104,                11
MAKE_STUB Proxy_XInputOrd108,                12
MAKE_STUB Proxy_XInputOrd109,                13

END
