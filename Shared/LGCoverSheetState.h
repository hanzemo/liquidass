#ifndef LG_COVER_SHEET_STATE_H
#define LG_COVER_SHEET_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#if __has_include(<roothide.h>)
#include <roothide.h>
#else
#ifndef jbroot
#define jbroot(path) (path)
#endif
#endif

#define LG_COVER_SHEET_STATE_MAGIC 0x4c474353u

// Name of the cross-process file, used by the cleanup routines so that they
// never unlink a file some other process still has mmap'd.
#define LG_COVER_SHEET_STATE_BASENAME "liquidglass-coversheet-state.bin"

static inline const char *LGCoverSheetStatePath(void) {
    return "/var/mobile/Library/Accessibility/liquidglass-coversheet-state.bin";
}

typedef struct {
    uint32_t magic;
    uint32_t sequence;
    uint32_t active;

    uint32_t deviceOrientation;
    float originXRatio;
    float originYRatio;
    float pixelsPerPoint;
} LGCoverSheetSharedState;

// No mmap any more.
//
// The previous implementation kept a MAP_SHARED view of this file cached in a
// static and wrote through it every DisplayLink tick. A write into a page that
// the kernel has already dropped faults with
// EXC_BAD_ACCESS (SIGBUS) / KERN_PROTECTION_FAILURE - the crash in issue #93
// and the follow-up crashes on CoverSheet dismiss. Revalidating with stat()
// cannot prevent it: truncating the file to 0 and writing it back to 28 bytes
// keeps st_dev, st_ino and st_size identical while every page is gone.
//
// pread/pwrite are syscalls: a stale file makes them fail with -1, never
// SIGBUS. The cost is two syscalls per frame at 60 Hz, which is nothing next
// to the render work either side of it.
//
// Consistency across the two processes still comes from the odd/even
// `sequence` counter: a writer bumps it to odd, fills in the payload, bumps it
// to even; a reader retries while it is odd or changed underneath it.

static inline void
LGCoverSheetWriteSharedState(bool active, float originXRatio,
                             float originYRatio, float pixelsPerPoint,
                             uint32_t deviceOrientation) {
    int fd = open(LGCoverSheetStatePath(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return;

    LGCoverSheetSharedState current = {};
    ssize_t read = pread(fd, &current, sizeof(current), 0);
    uint32_t sequence = 0;
    if (read == (ssize_t)sizeof(current) &&
        current.magic == LG_COVER_SHEET_STATE_MAGIC) {
        sequence = current.sequence;
    }

    // Odd sequence = "payload is being rewritten".
    uint32_t writing = (sequence + 1u) | 1u;
    LGCoverSheetSharedState odd = { .magic = LG_COVER_SHEET_STATE_MAGIC,
                                    .sequence = writing };
    if (pwrite(fd, &odd, sizeof(odd), 0) != (ssize_t)sizeof(odd)) {
        close(fd);
        return;
    }

    LGCoverSheetSharedState payload = {
        .magic = LG_COVER_SHEET_STATE_MAGIC,
        .sequence = writing + 1u,
        .active = active ? 1u : 0u,
        .deviceOrientation = deviceOrientation,
        .originXRatio = originXRatio,
        .originYRatio = originYRatio,
        .pixelsPerPoint = pixelsPerPoint,
    };
    // Never shrink: a longer file is harmless, a shorter one could be seen as
    // a half-written struct by the other process.
    if (pwrite(fd, &payload, sizeof(payload), 0) != (ssize_t)sizeof(payload)) {
        close(fd);
        return;
    }
    close(fd);
}

static inline bool
LGCoverSheetReadSharedState(LGCoverSheetSharedState *snapshot) {
    if (!snapshot) return false;

    int fd = open(LGCoverSheetStatePath(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        LGCoverSheetSharedState first = {};
        if (pread(fd, &first, sizeof(first), 0) != (ssize_t)sizeof(first)) break;
        if (first.magic != LG_COVER_SHEET_STATE_MAGIC) break;
        if (first.sequence & 1u) continue;

        LGCoverSheetSharedState second = {};
        if (pread(fd, &second, sizeof(second), 0) != (ssize_t)sizeof(second)) break;
        if (second.magic != LG_COVER_SHEET_STATE_MAGIC) break;
        if (first.sequence != second.sequence) continue;

        memcpy(snapshot, &second, sizeof(*snapshot));
        ok = true;
    }
    close(fd);
    return ok;
}

// Kept for source compatibility with the cleanup paths; there is no cached
// mapping to drop any more.
static inline void LGCoverSheetInvalidateSharedState(void) {
}

#endif
