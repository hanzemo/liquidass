#ifndef LG_COVER_SHEET_STATE_H
#define LG_COVER_SHEET_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#if __has_include(<roothide.h>)
#include <roothide.h>
#else
#ifndef jbroot
#define jbroot(path) (path)
#endif
#endif

#define LG_COVER_SHEET_STATE_MAGIC 0x4c474353u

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

// Name of the cross-process file, used by the cleanup routines so that they
// never unlink a file some other process still has open.
#define LG_COVER_SHEET_STATE_BASENAME "liquidglass-coversheet-state.bin"

// ---------------------------------------------------------------------------
// Why this no longer uses mmap()
//
// The previous implementation mapped the state file with MAP_SHARED and kept
// the mapping cached. Both SpringBoard and backboardd read/write that same
// file, so any of these invalidated the mapping of the *other* process:
//
//   - unlink() while a mapping is live (both then fault on the first access)
//   - ftruncate() to a smaller size, which drops the file's pages
//   - truncate-to-0 followed by writing the 28 bytes back: st_dev, st_ino and
//     st_size all look unchanged, so a stat() based revalidation cannot tell
//     that the pages backing the old mapping are gone
//
// The last case reproduced as EXC_BAD_ACCESS (SIGBUS) /
// KERN_PROTECTION_FAILURE on the first write of a CoverSheet dismiss gesture,
// right after a page had been dropped (see issue #93).
//
// A bad file descriptor or a failed read/write is something we can handle;
// a fault on a stale mapping is not. pread()/pwrite() therefore replace
// mmap() here: they either succeed or return -1, and cannot raise SIGBUS.
// The cost is two syscalls per access, which is negligible next to the
// 60 Hz display-link tick that drives them.
// ---------------------------------------------------------------------------

static inline int LGCoverSheetOpen(void) {
    // O_CLOEXEC so a fork/exec of a helper cannot inherit the handle.
    return open(LGCoverSheetStatePath(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
}

static inline void
LGCoverSheetWriteSharedState(bool active, float originXRatio,
                             float originYRatio, float pixelsPerPoint,
                             uint32_t deviceOrientation) {
    int fd = LGCoverSheetOpen();
    if (fd < 0) return;

    LGCoverSheetSharedState state = {};

    // Read what is there so the sequence keeps increasing across processes.
    // A fresh or zero-length file simply yields nothing and we start at 0.
    LGCoverSheetSharedState previous = {};
    if (pread(fd, &previous, sizeof(previous), 0) == (ssize_t)sizeof(previous) &&
        previous.magic == LG_COVER_SHEET_STATE_MAGIC) {
        state.sequence = previous.sequence;
    }

    // Publish the "a write is in progress" odd marker first, then the payload,
    // then the even marker. Readers poll for an even sequence. This is the
    // same seqlock protocol the mmap version used; it just goes through
    // pread()/pwrite() now.
    uint32_t writing = (state.sequence + 1u) | 1u;

    LGCoverSheetSharedState busy = state;
    busy.magic = LG_COVER_SHEET_STATE_MAGIC;
    busy.sequence = writing;
    if (pwrite(fd, &busy, sizeof(busy), 0) != (ssize_t)sizeof(busy)) {
        close(fd);
        return;
    }

    state.magic = LG_COVER_SHEET_STATE_MAGIC;
    state.active = active ? 1u : 0u;
    state.deviceOrientation = deviceOrientation;
    state.originXRatio = originXRatio;
    state.originYRatio = originYRatio;
    state.pixelsPerPoint = pixelsPerPoint;
    state.sequence = writing + 1u;

    // A short write leaves the odd sequence behind, so readers keep rejecting
    // the record instead of consuming a half-updated snapshot.
    (void)pwrite(fd, &state, sizeof(state), 0);
    close(fd);
}

static inline bool
LGCoverSheetReadSharedState(LGCoverSheetSharedState *snapshot) {
    if (!snapshot) return false;

    int fd = open(LGCoverSheetStatePath(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    bool ok = false;
    for (int attempt = 0; attempt < 4; attempt++) {
        LGCoverSheetSharedState state = {};
        ssize_t count = pread(fd, &state, sizeof(state), 0);
        if (count != (ssize_t)sizeof(state)) break;

        if (state.magic != LG_COVER_SHEET_STATE_MAGIC) break;
        // Odd sequence means a writer is mid-update; retry.
        if (state.sequence & 1u) continue;

        *snapshot = state;
        ok = true;
        break;
    }

    close(fd);
    return ok;
}

// Kept for the cleanup routines: there is no mapping to invalidate any more,
// but callers still need a way to say "the file is about to be removed".
static inline void LGCoverSheetInvalidateSharedState(void) {}

#endif
