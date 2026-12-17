#pragma once

#include "lib.hpp"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace dynbg::sd {

namespace detail {

constexpr u32 kSfciMagic = 0x49434653; // "SFCI"
constexpr u32 kSfcoMagic = 0x4F434653; // "SFCO"

static inline u32* TlsIpc() {
    return reinterpret_cast<u32*>(armGetTls());
}

static inline u64 EncodeServiceName(const char* name) {
    u64 v = 0;
    for (int i = 0; i < 8 && name[i] != '\0'; ++i)
        v |= static_cast<u64>(static_cast<u8>(name[i])) << (i * 8);
    return v;
}

static inline Result CmifParseResult(u32* tls, Handle* outMoveHandle = nullptr, u32** outRaw = nullptr) {
    const u32 h0 = tls[0];
    const u32 h1 = tls[1];
    const u32 numPtrs = (h0 >> 16) & 0xF;
    const u32 numSend = (h0 >> 20) & 0xF;
    const u32 numRecv = (h0 >> 24) & 0xF;
    const u32 numExch = (h0 >> 28) & 0xF;
    const bool hasSpecial = (h1 & (1u << 31)) != 0;

    u32 idx = 2;
    if (hasSpecial) {
        const u32 sh = tls[idx++];
        const bool hasPid = (sh & 1u) != 0;
        const u32 numCopy = (sh >> 1) & 0xF;
        const u32 numMove = (sh >> 5) & 0xF;
        if (hasPid) idx += 2;
        idx += numCopy;
        if (outMoveHandle && numMove > 0)
            *outMoveHandle = static_cast<Handle>(tls[idx]);
        idx += numMove;
    }
    idx += numPtrs * 2;
    idx += (numSend + numRecv + numExch) * 3;
    // Align to 16 bytes (4 u32s)
    idx = (idx + 3u) & ~3u;
    if (tls[idx] != kSfcoMagic)
        return 0xFE01;
    const Result rc = static_cast<Result>(tls[idx + 2]);
    if (outRaw)
        *outRaw = &tls[idx + 4];
    return rc;
}

static Result ConnectSm(Handle* outSm) {
    Handle h = INVALID_HANDLE;
    Result rc = svcConnectToNamedPort(&h, "sm:");
    if (R_FAILED(rc)) return rc;

    // sm: RegisterClient (cmd 0), SendPid, InRaw = u64(0)
    // Header(2) + Special(1) + Pid(2) = idx 5 -> prePad 3 -> SFCI at tls[8]
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u; // Request
    tls[1] = (1u << 31) | 10u; // hasSpecial | rawSize(8 + 2 u32s)
    tls[2] = 1u; // SendPid
    tls[8] = kSfciMagic;
    tls[10] = 0u; // RegisterClient
    // tls[12..13] = 0
    rc = svcSendSyncRequest(h);
    if (R_SUCCEEDED(rc)) rc = CmifParseResult(tls);
    if (R_FAILED(rc)) {
        svcCloseHandle(h);
        return rc;
    }
    *outSm = h;
    return 0;
}

static Result SmGetService(Handle sm, const char* name, Handle* outSvc) {
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u;
    tls[1] = 10u; // rawSize (4 header + 2 u64 + 4 pad)
    tls[4] = kSfciMagic;
    tls[6] = 1u; // GetService
    const u64 enc = EncodeServiceName(name);
    std::memcpy(&tls[8], &enc, sizeof(enc));

    Result rc = svcSendSyncRequest(sm);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls, outSvc);
}

static Result FspSetCurrentProcess(Handle fsp) {
    // Header(2) + Special(1) + Pid(2) = idx 5 -> prePad 3 -> SFCI at tls[8]
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u;
    tls[1] = (1u << 31) | 10u;
    tls[2] = 1u; // SendPid
    tls[8] = kSfciMagic;
    tls[10] = 1u; // SetCurrentProcess
    Result rc = svcSendSyncRequest(fsp);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls);
}

static Result FspOpenSdCard(Handle fsp, Handle* outFs) {
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u;
    tls[1] = 8u;
    tls[4] = kSfciMagic;
    tls[6] = 18u; // OpenSdCardFileSystem
    Result rc = svcSendSyncRequest(fsp);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls, outFs);
}

static void FillSendStatic(u32* desc, u32 index, const void* ptr, u32 size) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    desc[0] = (index & 0x3Fu)
            | ((static_cast<u32>(addr >> 36) & 0xFu) << 6)
            | ((static_cast<u32>(addr >> 32) & 0xFu) << 12)
            | ((size & 0xFFFFu) << 16);
    desc[1] = static_cast<u32>(addr & 0xFFFFFFFFu);
}

static void FillSendBuffer(u32* desc, const void* ptr, u32 size, u32 flags = 0) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    desc[0] = size;
    desc[1] = static_cast<u32>(addr & 0xFFFFFFFFu);
    desc[2] = (flags & 0x3u)
            | ((static_cast<u32>(addr >> 36) & 0xFu) << 2)
            | ((static_cast<u32>(addr >> 32) & 0xFu) << 28);
}

static Result FsCreateDirectory(Handle sdfs, const char* path) {
    alignas(16) char buf[0x301]{};
    std::strncpy(buf, path, sizeof(buf) - 1);

    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u | (1u << 16); // 1 SendStatic (X)
    tls[1] = 8u;
    FillSendStatic(&tls[2], 0, buf, sizeof(buf));
    tls[4] = kSfciMagic;
    tls[6] = 2u; // CreateDirectory
    Result rc = svcSendSyncRequest(sdfs);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls);
}

static Result FsCreateFile(Handle sdfs, const char* path) {
    alignas(16) char buf[0x301]{};
    std::strncpy(buf, path, sizeof(buf) - 1);

    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u | (1u << 16); // 1 SendStatic (X)
    tls[1] = 12u; // 4 hdr + 4 data (u32 mode, u32 pad, s64 size) + 4 pad
    FillSendStatic(&tls[2], 0, buf, sizeof(buf));
    tls[4] = kSfciMagic;
    tls[6] = 0u; // CreateFile
    // mode=0, size=0
    Result rc = svcSendSyncRequest(sdfs);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls);
}

static Result FsOpenFile(Handle sdfs, const char* path, u32 mode, Handle* outFile) {
    alignas(16) char buf[0x301]{};
    std::strncpy(buf, path, sizeof(buf) - 1);

    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u | (1u << 16); // 1 SendStatic (X)
    tls[1] = 9u; // 4 pad + 4 hdr + 1 u32 mode
    FillSendStatic(&tls[2], 0, buf, sizeof(buf));
    tls[4] = kSfciMagic;
    tls[6] = 8u; // OpenFile
    tls[8] = mode;
    Result rc = svcSendSyncRequest(sdfs);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls, outFile);
}

static Result FileGetSize(Handle file, s64* outSize) {
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u;
    tls[1] = 8u;
    tls[4] = kSfciMagic;
    tls[6] = 4u; // GetSize
    Result rc = svcSendSyncRequest(file);
    if (R_FAILED(rc)) return rc;
    u32* raw = nullptr;
    rc = CmifParseResult(tls, nullptr, &raw);
    if (R_SUCCEEDED(rc) && raw && outSize)
        std::memcpy(outSize, raw, sizeof(s64));
    return rc;
}

static Result FileWrite(Handle file, s64 offset, const void* data, u64 size) {
    u32* tls = TlsIpc();
    std::memset(tls, 0, 0x80);
    tls[0] = 4u | (1u << 20); // 1 SendBuffer (A)
    tls[1] = 14u; // 4 pad + 4 hdr + 6 data (u32 opt, u32 pad, s64 off, u64 sz)
    // IFile::Write requires HipcBufferMode_NonSecure (flags = 1)!
    FillSendBuffer(&tls[2], data, static_cast<u32>(size), 1);
    // idx after 1 SendBuffer (3 u32s): 2+3=5 -> align 4 -> 8
    tls[8] = kSfciMagic;
    tls[10] = 1u; // Write
    tls[12] = 1u; // WriteOption_Flush
    tls[13] = 0u;
    std::memcpy(&tls[14], &offset, sizeof(offset));
    std::memcpy(&tls[16], &size, sizeof(size));

    Result rc = svcSendSyncRequest(file);
    if (R_FAILED(rc)) return rc;
    return CmifParseResult(tls);
}

static std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
static Handle g_fsp = INVALID_HANDLE;
static Handle g_sdfs = INVALID_HANDLE;
static bool g_triedInit = false;

static bool EnsureMounted() {
    if (g_sdfs != INVALID_HANDLE) return true;
    if (g_triedInit) return false;
    g_triedInit = true;

    Handle sm = INVALID_HANDLE;
    if (R_FAILED(ConnectSm(&sm))) return false;
    Handle fsp = INVALID_HANDLE;
    Result rc = SmGetService(sm, "fsp-srv", &fsp);
    svcCloseHandle(sm);
    if (R_FAILED(rc)) return false;

    if (R_FAILED(FspSetCurrentProcess(fsp))) {
        svcCloseHandle(fsp);
        return false;
    }

    Handle sdfs = INVALID_HANDLE;
    if (R_FAILED(FspOpenSdCard(fsp, &sdfs))) {
        svcCloseHandle(fsp);
        return false;
    }

    g_fsp = fsp;
    g_sdfs = sdfs;
    FsCreateDirectory(g_sdfs, "/config");
    FsCreateDirectory(g_sdfs, "/config/qlaunch-dynbg");
    return true;
}

} // namespace detail

static inline void LogLine(const char* fmt, ...) {
    while (detail::g_lock.test_and_set(std::memory_order_acquire)) {}

    if (detail::EnsureMounted()) {
        alignas(16) char line[256];
        va_list ap;
        va_start(ap, fmt);
        int len = std::vsnprintf(line, sizeof(line) - 2, fmt, ap);
        va_end(ap);
        if (len > 0) {
            if (len > static_cast<int>(sizeof(line) - 2))
                len = static_cast<int>(sizeof(line) - 2);
            line[len++] = '\n';
            line[len] = '\0';

            constexpr const char* kPath = "/config/qlaunch-dynbg/debug.log";
            Handle file = INVALID_HANDLE;
            // OpenMode_Write (2) | OpenMode_Append (4) = 6
            if (R_FAILED(detail::FsOpenFile(detail::g_sdfs, kPath, 6, &file))) {
                detail::FsCreateFile(detail::g_sdfs, kPath);
                detail::FsOpenFile(detail::g_sdfs, kPath, 6, &file);
            }
            if (file != INVALID_HANDLE) {
                s64 off = 0;
                if (R_SUCCEEDED(detail::FileGetSize(file, &off))) {
                    detail::FileWrite(file, off, line, static_cast<u64>(len));
                }
                svcCloseHandle(file);
            }
        }
    }

    detail::g_lock.clear(std::memory_order_release);
}

} // namespace dynbg::sd
