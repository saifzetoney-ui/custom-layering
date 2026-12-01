// Hand-built static TLS for runtime-free fixtures. The CRT normally supplies
// _tls_used; without it the fixture defines the directory, and link.exe
// points IMAGE_DIRECTORY_ENTRY_TLS at the `_tls_used` symbol. Pointer
// members (not ULONGLONG) keep the directory statically initialized with
// relocations, since no CRT runs dynamic initializers.
#pragma once

#pragma section(".tls$B", read, write)
#pragma section(".rdata$T", read)
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:_tls_index")

typedef void(__stdcall* XcTlsCallback)(void* module, unsigned long reason, void* reserved);

struct XcTlsDirectory {
    const void* start;
    const void* end;
    unsigned long* index;
    const XcTlsCallback* callbacks;
    unsigned long zero_fill;
    unsigned long characteristics;
};
