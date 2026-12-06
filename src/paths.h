#ifndef NQ_PATHS_H
#define NQ_PATHS_H

#include <limits.h>
#include <stddef.h>

#include "compat.h"
#include "util.h"

/* Everything derived from the grid's directory and environment. A directory
 * has one grid per environment: the unnamed default one, and any number of
 * named ones (`nuq -e NAME ...`), each with its own broker, queue and tmux
 * session, for agents that work on something else. */
typedef struct {
    char dir[PATH_MAX];      /* realpath of the grid directory */
    char env[33];            /* environment name; "" for the default one */
    char work[PATH_MAX];     /* where the agents start: dir, or the
                                environment's own directory (a worktree) */
    char grid[9];            /* 8 hex chars, hash of dir and env */
    char envroot[PATH_MAX];  /* holds a directory per named environment */
#ifdef _WIN32
    char rundir[PATH_MAX];   /* lock and env files; the pipes are named apart */
#else
    char rundir[128];        /* sockets and lock; short because of sun_path */
#endif
    char statedir[PATH_MAX]; /* journal and broker log */
    char rpc_url[192];       /* ipc://<rundir>/rpc.sock */
    char ev_url[192];        /* ipc://<rundir>/events.sock */
#ifdef _WIN32
    char lockfile[PATH_MAX + 16];
#else
    char lockfile[192];
#endif
    char journal[PATH_MAX];
    char logfile[PATH_MAX];
    char session[96];        /* tmux session name */
} nq_paths;

/* dir: explicit directory, else $NUQ_DIR, else the current directory.
 * env: explicit environment, else $NUQ_ENV, else the default one; "default"
 * and "-" also name the default one. */
int paths_init(nq_paths *p, const char *dir, const char *env, char *err, size_t errlen);
/* Appends "<self> -C <dir> -e <env>": the start of a nuq command line that
 * acts on this grid. */
void paths_self_args(const nq_paths *p, const char *self, av_t *av);
/* Records the directory a named environment's agents start in. */
int paths_set_work(nq_paths *p, const char *work, char *err, size_t errlen);
/* Creates rundir (0700, owner-checked) and statedir. */
int paths_mkdirs(const nq_paths *p, char *err, size_t errlen);

#endif
