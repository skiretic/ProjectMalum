/* mfv3d_iokit.h - libmfv3d backend over the Malum kernel's IOAccelV3DUserClient
 * (drivers/v3d71/malum_v3d_service.cpp), using only the existing selectors:
 *   0 GET_INFO, 2 CREATE_BO, 3 FREE_BO, 4 SUBMIT_TFU, 5 SUBMIT_CL, 7 CACHE_SYNC
 * and clientMemoryForType(type = BO handle) for CPU mappings.
 *
 * Queued CL and compute submissions use completion sequence numbers.
 * CPU access and release are ordered after the last resource use. */
#ifndef MFV3D_IOKIT_H
#define MFV3D_IOKIT_H

#include "mfv3d.h"
#include "../../v3d_jobs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The last WAIT_SEQNO that failed: what was waited for, how long, and what the kernel then
 * reported about the queue and the job (QUERY_QUEUE of that seqno, v3d_jobs.h). */
struct mf_wait_note {
    uint64_t seqno; /* 0: no failed wait since the last submit */
    uint32_t kr;
    uint32_t timeout_us;
    uint64_t waited_us;
    uint32_t words; /* how many of q[] the kernel filled */
    uint64_t q[MALUM_QUEUE_DETAIL_WORDS];
};

struct mf_iokit {
    uint32_t service; /* io_service_t */
    uint32_t conn;    /* io_connect_t */
    MalumGpuInfo info;
    uint64_t last_job_us; /* kernel-measured duration of the last submit */
    uint32_t last_kr;     /* kern_return_t of the last failing call */
    uint32_t live_bos;
    bool queued_compute;     /* extended queue statistics and CSD2 */
    unsigned render_pending; /* retained AIR passes on this connection */
    bool csd_queue;          /* queue compute (CSD2) behind earlier jobs even without retained passes */
    /* csasync: the next queued compute job that needs no cache maintenance after it is not waited for;
     * csd_seqno is its number, 0 if it has run */
    bool csd_async;
    uint64_t csd_seqno;
    bool borrowed; /* conn belongs to someone else (mf_iokit_attach) */
    uint64_t last_seqno;
    uint32_t wait_timeout_us; /* WAIT_SEQNO timeout for synchronous submits (default 2 s) */
    struct mf_wait_note last_wait;
    /* job census (mf_perf_tracing): the last queued job, run alone. Submit to retired, and what its
    * binning alone took when it was run a second time (the kernel's clock); 0 = no binning. */
    uint32_t census_us, census_bin_us;
};

/* "; ..." describing k->last_wait for an error message, or "" (always NUL-terminated). */
void mf_iokit_describe_wait(const struct mf_iokit *k, char *buf, size_t size);

/* seqcache: a wait for a job that an earlier wait saw retired asks the kernel only if a later or the same
 * job failed (after Pectin's completed-job cache by Cosmo, MIT). Off by default. */
extern bool mf_iokit_seq_cache;
/* a job that finds the kernel's queue full waits for room (default), whoever filled it */
extern bool mf_iokit_wait_room;

/* CPU cache maintenance. "ranges": where a job uses a known part of a buffer, only that part. "reads": none after a
 * job for buffers it cannot write. Both need a kernel that knows them, which is asked once. */
void mf_iokit_set_cleaning(bool ranges, bool reads);
bool mf_iokit_cleans_reads(void);
/* The kernel knows buffers that need no maintenance (MALUM_JOB_CLEAN). Then a job is never synced from here, and nobody
 * has to wait for the one before it. */
struct mf_iokit;
bool mf_iokit_takes_clean(struct mf_iokit *k);
uint32_t mf_iokit_job_bos(struct mf_iokit *k); /* most buffers of a render job */
void mf_iokit_clean_lines(const void *at, size_t bytes);
/* the same in two steps, for several buffers: push each, then one barrier */
void mf_iokit_push_lines(const void *at, size_t bytes);
void mf_iokit_lines_done(void);
/* who asks, for the frame log */
enum mf_clean_caller {
    MF_CLEAN_RENDER,
    MF_CLEAN_COMPUTE_BEFORE,
    MF_CLEAN_COMPUTE_AFTER,
    MF_CLEAN_TILING, /* texture copies for sampling */
    MF_CLEAN_BLIT,   /* buffer and texture copies of the blit encoder */
    MF_CLEAN_APP,    /* didModifyRange: and buffers made from bytes */
    MF_CLEAN_CALLERS
};
struct mf_clean_total {
    uint64_t calls, ns, bytes; /* bytes: of ranges, what a whole buffer has is the kernel's to say */
};
void mf_clean_totals(struct mf_clean_total out[MF_CLEAN_CALLERS]);
/* The buffer's lines with [va, va + bytes), or all of them (0 bytes, or the range was refused). */
uint32_t mf_iokit_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes,
                        enum mf_clean_caller who);

extern const struct mf_backend_ops mf_iokit_ops;

/* Use a user client someone else opened (e.g. the Metal stand-in's), so BO
 * handles are shared with it; close does not close the connection. */
bool mf_iokit_attach(struct mf_iokit *k, uint32_t conn, FILE *log);

/* Find MalumV3DAccelerator, open a user client and read GET_INFO. */
bool mf_iokit_open(struct mf_iokit *k, FILE *log);
/* Close the user client; the kernel frees any BO this client still owns. */
void mf_iokit_close(struct mf_iokit *k);
/* CACHE_SYNC (clean + invalidate the CPU cache lines of a BO). */
bool mf_iokit_cache_sync(struct mf_iokit *k, const struct mf_bo *bo);
/* uAPI v2 async CL submit: returns seqno (> 0) on success, 0 on failure.
 * When s->bo_nosync_mask != 0, skips kernel-wide cache sync (pre-syncs only
 * non-nosync BOs) and sets *out_need_post_sync = true so the caller syncs
 * the target BO after mf_iokit_wait_seqno(). */
uint64_t mf_iokit_submit_cl_async(struct mf_iokit *k, const struct mf_submit_cl *s, bool *out_need_post_sync);
/* Complete cache maintenance after an asynchronous render receipt. */
bool mf_iokit_finish_cl(struct mf_iokit *k, const struct mf_submit_cl *s, uint64_t seqno, bool post);
/* uAPI v2 wait for a submitted seqno; false on timeout or GPU failure. */
/* "jobcheck" in malum_on (diagnostic builds): copies of the memory a job reads, compared when it is sent and when it
 * is done. A difference: the CPU wrote there too early. mf_check_range notes memory of the compositor's batch
 * 'id', or of the pass that this thread is ending (0), which goes with a batch (mf_check_fold) or as a job of its own
 * (mf_check_sent, 0). 'say' gets a line for each difference, and now and then how much was compared. */
extern bool mf_iokit_long_jobs; /* false: 64 buffers for a render job at most ("longjobs" in malum_off) */
extern bool
    mf_iokit_user_clean; /* false: the kernel cleans all that a job uses, nobody here does ("userclean" in malum_off) */
/* For tests: memory that no job uses any more is filled with NaNs and cleaned to RAM. A job that reads what an earlier one left there
 * then lacks parts each time, not only when the two differ. */
void mf_poison(void *at, size_t bytes);
extern bool mf_poison_heaps; /* the tiler heap, before each job that takes it */
extern bool
    mf_iokit_flush_between; /* with mf_iokit_job_ahead false: the GPU's caches are emptied after each job */
extern bool
    mf_iokit_job_ahead; /* false: each job is waited for before the next one ("jobahead" in malum_off) */
/* For tests, what happens before a job to the buffers that it marks as clean (no_sync), which nobody cleans otherwise. 1, "syncall" in
 * malum_on: the kernel cleans and invalidates all of each. 2, "syncother": it does that to as many bytes of a buffer that no job uses,
 * so the time is about the same and the marked ones stay as they are. mf_marked_tell: at most every 5 s, how much that was. */
extern int mf_iokit_marked;
void mf_marked_tell(void (*say)(const char *), uint64_t others);
/* true: no buffer is created or given back while a job of this program runs, as the kernel empties the GPU's caches
 * for that ("bufwait" in malum_on) */
extern bool mf_iokit_buffers_wait;
void mf_iokit_before_buffers(uint32_t conn);
/* MALUM_CREATE_BUFFER, with what the buffer is for where the kernel takes that (malum_buffer_kind). Returns a kern_return_t. */
int mf_iokit_create(uint32_t conn, uint64_t bytes, const char *kind, uint64_t out[3], uint32_t *count);
extern bool mf_check_on;
void mf_check_set(bool on, void (*say)(const char *));
void mf_check_range(uint64_t id, const char *kind, const void *map, uint64_t lo, uint64_t hi);
void mf_check_fold(uint64_t id);
void mf_check_sent(uint64_t id, uint64_t seq);
uint64_t mf_iokit_last_sent(void); /* the last job that this process has queued, by any thread; 0: none */
bool mf_iokit_wait_seqno(struct mf_iokit *k, uint64_t seqno);
/* Mali-G77: the GPU failed too often and gets no jobs for a while (gpu_health.h). Draw with the CPU. */
bool mf_iokit_gpu_off(void);
extern bool mf_iokit_force_off;
/* uAPI v2 TFU (SUBMIT_TFU2): queued behind this client's earlier jobs, so it
 * reads what they wrote and later jobs read what it writes, without a wait.
 * Pre-syncs the BOs outside s->bo_pre_nosync_mask now. A job that needs a
 * post-sync (a CPU-visible destination) is refused: returns 0 without
 * submitting, as on failure. Returns the seqno (> 0) otherwise. */
uint64_t mf_iokit_submit_tfu_async(struct mf_iokit *k, const struct mf_submit_tfu *s);

#ifdef __cplusplus
}
#endif

#endif
