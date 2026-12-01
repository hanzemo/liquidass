#ifndef LG_COVER_SHEET_STATE_H
#define LG_COVER_SHEET_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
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
// never unlink a file some other process still has mmap'd.
#define LG_COVER_SHEET_STATE_BASENAME "liquidglass-coversheet-state.bin"

typedef struct {
    LGCoverSheetSharedState *mapping;
    size_t length;
    dev_t device;
    ino_t inode;
    bool writable;
    pid_t owner; // process that created the current mapping
} LGCoverSheetMapping;

static inline void LGCoverSheetUnmapState(LGCoverSheetMapping *cache) {
    if (!cache) return;
    if (cache->mapping && cache->mapping != MAP_FAILED && cache->length) {
        munmap(cache->mapping, cache->length);
    }
    memset(cache, 0, sizeof(*cache));
}

// Returns true when the cached mapping still refers to the very same inode
// that currently lives at LGCoverSheetStatePath().
//
// If the file has been unlinked (or replaced by a fresh one) the cached
// mapping must be dropped: keeping it around means either reading a stale
// copy of the state, or touching pages of a file that no longer has any
// pages resident -> SIGBUS / KERN_PROTECTION_FAILURE.
static inline bool LGCoverSheetMappingIsCurrent(const LGCoverSheetMapping *cache) {
    if (!cache || !cache->mapping || cache->mapping == MAP_FAILED) return false;

    struct stat onDisk = {};
    if (stat(LGCoverSheetStatePath(), &onDisk) != 0) return false;
    if (onDisk.st_dev != cache->device || onDisk.st_ino != cache->inode)
        return false;

    // A writer inside this process already ftruncate()d the file to the
    // payload size; a shorter file means it was re-created behind our back.
    if ((off_t)cache->length > onDisk.st_size) return false;

    return true;
}

static inline LGCoverSheetMapping *LGCoverSheetReadOnlyMappingStorage(void) {
    static LGCoverSheetMapping storage;
    return &storage;
}

static inline LGCoverSheetMapping *LGCoverSheetWritableMappingStorage(void) {
    static LGCoverSheetMapping storage;
    return &storage;
}

static inline LGCoverSheetSharedState *
LGCoverSheetMapSharedState(bool writable) {
    LGCoverSheetMapping *cache = writable
        ? LGCoverSheetWritableMappingStorage()
        : LGCoverSheetReadOnlyMappingStorage();

    // Only the writer must own the mapping, because it re-runs ftruncate() on
    // every (re)creation. Readers opened the old inode with O_RDONLY and would
    // get SIGBUS if somebody truncated that inode under them.
    bool canReuse = LGCoverSheetMappingIsCurrent(cache) &&
                    (!writable || cache->owner == getpid());
    if (canReuse) return cache->mapping;

    LGCoverSheetUnmapState(cache);

    int flags = writable ? (O_RDWR | O_CREAT) : O_RDONLY;
    int fd = open(LGCoverSheetStatePath(), flags | O_CLOEXEC, 0666);
    if (fd < 0) return NULL;

    if (writable) {
        struct stat info = {};
        if (fstat(fd, &info) != 0) {
            close(fd);
            return NULL;
        }
        // Never shrink an inode another process may still have mapped: only
        // grow it to the size this build expects.
        if (info.st_size < (off_t)sizeof(LGCoverSheetSharedState) &&
            ftruncate(fd, (off_t)sizeof(LGCoverSheetSharedState)) != 0) {
            close(fd);
            return NULL;
        }
    }

    struct stat info = {};
    if (fstat(fd, &info) != 0 ||
        info.st_size < (off_t)sizeof(LGCoverSheetSharedState)) {
        close(fd);
        return NULL;
    }

    // Map a whole number of pages, never more than the file actually holds.
    // mmap() only guarantees access to the file-backed bytes; anything past
    // the last complete page is not backed by the inode and faults with
    // SIGBUS as soon as a page boundary is crossed.
    size_t pageSize = (size_t)sysconf(_SC_PAGESIZE);
    if (!pageSize) pageSize = 4096;
    size_t length = sizeof(LGCoverSheetSharedState);
    length = ((length + pageSize - 1) / pageSize) * pageSize;
    if (length > (size_t)info.st_size)
        length = (size_t)info.st_size;
    if (length < sizeof(LGCoverSheetSharedState)) {
        close(fd);
        return NULL;
    }

    int protection = PROT_READ | (writable ? PROT_WRITE : 0);
    void *mapping = mmap(NULL, length, protection, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        close(fd);
        return NULL;
    }

    cache->mapping = (LGCoverSheetSharedState *)mapping;
    cache->length = length;
    cache->device = info.st_dev;
    cache->inode = info.st_ino;
    cache->writable = writable;
    cache->owner = getpid();
    close(fd);

    if (writable && cache->mapping->magic != LG_COVER_SHEET_STATE_MAGIC) {
        memset(cache->mapping, 0, sizeof(*cache->mapping));
        cache->mapping->magic = LG_COVER_SHEET_STATE_MAGIC;
    }
    return cache->mapping;
}

// Drops both cached mappings. Call this right before a shared-state file is
// removed so that no process-local pointer into the old inode survives.
//
// The storage helpers already return a pointer to the file-scope static, so
// it must be passed straight through: taking its address again would yield
// an rvalue ("cannot take the address of an rvalue").
static inline void LGCoverSheetInvalidateSharedState(void) {
    LGCoverSheetUnmapState(LGCoverSheetWritableMappingStorage());
    LGCoverSheetUnmapState(LGCoverSheetReadOnlyMappingStorage());
}

static inline void
LGCoverSheetWriteSharedState(bool active, float originXRatio,
                             float originYRatio, float pixelsPerPoint,
                             uint32_t deviceOrientation) {
    LGCoverSheetSharedState *state = LGCoverSheetMapSharedState(true);
    if (!state || state->magic != LG_COVER_SHEET_STATE_MAGIC) return;

    uint32_t sequence =
        __atomic_load_n(&state->sequence, __ATOMIC_RELAXED);
    uint32_t writing = (sequence + 1u) | 1u;
    __atomic_store_n(&state->sequence, writing, __ATOMIC_RELEASE);
    state->active = active ? 1u : 0u;
    state->deviceOrientation = deviceOrientation;
    state->originXRatio = originXRatio;
    state->originYRatio = originYRatio;
    state->pixelsPerPoint = pixelsPerPoint;
    __atomic_store_n(&state->sequence, writing + 1u, __ATOMIC_RELEASE);
}

static inline bool
LGCoverSheetReadSharedState(LGCoverSheetSharedState *snapshot) {
    if (!snapshot) return false;
    LGCoverSheetSharedState *state = LGCoverSheetMapSharedState(false);
    if (!state || state->magic != LG_COVER_SHEET_STATE_MAGIC) return false;

    for (int attempt = 0; attempt < 4; attempt++) {
        uint32_t before =
            __atomic_load_n(&state->sequence, __ATOMIC_ACQUIRE);
        if (before & 1u) continue;
        memcpy(snapshot, state, sizeof(*snapshot));
        uint32_t after =
            __atomic_load_n(&state->sequence, __ATOMIC_ACQUIRE);
        if (before == after && !(after & 1u) &&
            snapshot->magic == LG_COVER_SHEET_STATE_MAGIC) {
            return true;
        }
    }
    return false;
}

#endif
