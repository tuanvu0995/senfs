/* Shared between the two source files of the random file workload (fswl.c, fswl_data.c). */
#pragma once

#include "fsmodel.h"

#define ROOT SENFS_ROOT_INO

/* Results that mean "refused, nothing changed" wherever space or a full hash item can be the reason. */
#define REFUSED(r) ((r) == SENFS_ERR_NOSPC || (r) == SENFS_ERR_OVERFLOW || (r) == SENFS_ERR_MLINK)
/* Check an expectation about the result `r` of the call just made (r must be in scope), and count refusals.
 * Under error injection a miss is counted for the caller to handle. */
#define EXPECT(w, c) do { \
    if (r == SENFS_ERR_NOSPC) (w)->nospc++; \
    else if (REFUSED(r)) (w)->refused++; \
    if ((w)->tolerate) { if (!(c)) (w)->faults++; } else CHECK(c); \
} while (0)

/* fswl.c */
void fswl_quiet(struct fswl *w, bool on);
/* After an operation: node n must have a new mtime (m) and ctime (c) and have kept the others. */
void fswl_stamp(struct fswl *w, struct fsm_node *n, bool m, bool c);
struct fsm_node *fswl_pick(struct fswl *w, uint32_t type);
void fswl_pick_name(struct fswl *w, char *name);
struct fsm_node *fswl_model_unlink(struct fswl *w, struct fsm_node *d, const char *name);

/* fswl_data.c: the operations on file content. */
void fswl_set_size(struct fsm_node *n, uint64_t size);
void fswl_op_write(struct fswl *w);
void fswl_op_truncate(struct fswl *w);
void fswl_op_read(struct fswl *w);
void fswl_op_open(struct fswl *w);
void fswl_op_clone_file(struct fswl *w);
void fswl_op_clone_range(struct fswl *w);
