#pragma once

#include "common.hpp"

#define EXL_MODULE_NAME "qlaunch-dynbg"

#define EXL_USE_FAKEHEAP

namespace exl::setting {
    /* Ultra-minimal 16 KiB fake heap so qlaunch keeps virtually 100% of Applet Pool RAM. */
    constexpr size_t HeapSize = 0x4000;

    /* How large the JIT area will be for hooks. */
    constexpr size_t JitSize = 0x1000;

    /* How large the area will be inline hook pool. */
    constexpr size_t InlinePoolSize = 0x1000;

    /* How large the formatting buffer should be for logging. */
    constexpr size_t LogBufferSize = 256;

    static_assert(ALIGN_UP(JitSize, PAGE_SIZE) == JitSize, "");
    static_assert(ALIGN_UP(InlinePoolSize, PAGE_SIZE) == InlinePoolSize, "");
}
