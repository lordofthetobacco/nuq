#include "paths.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/un.h>
#include <unistd.h>
#endif

#include "util.h"

#define LONGEST_SOCK "/events.sock"

#ifdef _WIN32
/* Windows: no uid, no sun_path limit, no world-shared /tmp. The broker's
 * endpoints are named pipes, a flat namespace for the whole machine, so
 * their names come from a hash of the runtime directory: two grids, or two
 * test runs with their own XDG_RUNTIME_DIR, never share a broker. */
static int win_dirs(nq_paths *p, const char *base, char *err, size_t errlen)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    const char *local = getenv("LOCALAPPDATA");
    int n;
    if (rt && *rt)
        n = snprintf(p->rundir, sizeof p->rundir, "%s/nuq/%s", rt, p->grid);
    else if (local && *local)
        n = snprintf(p->rundir, sizeof p->rundir, "%s/nuq/run/%s", local, p->grid);
    else {
        snprintf(err, errlen, "neither XDG_RUNTIME_DIR nor LOCALAPPDATA is set");
        return -1;
    }
    if (n < 0 || (size_t)n >= sizeof p->rundir) {
        snprintf(err, errlen, "runtime directory path is too long");
        return -1;
    }
    nq_path_norm(p->rundir);
    uint64_t h = fnv1a64(p->rundir);
    snprintf(p->rpc_url, sizeof p->rpc_url, "ipc://nuq-%016llx-rpc", (unsigned long long)h);
    snprintf(p->ev_url, sizeof p->ev_url, "ipc://nuq-%016llx-ev", (unsigned long long)h);
    snprintf(p->lockfile, sizeof p->lockfile, "%s/daemon.lock", p->rundir);

    const char *state = getenv("XDG_STATE_HOME");
    if (state && *state)
        n = snprintf(p->statedir, sizeof p->statedir, "%s/nuq/%s", state, base);
    else if (local && *local)
        n = snprintf(p->statedir, sizeof p->statedir, "%s/nuq/state/%s", local, base);
    else
        n = snprintf(p->statedir, sizeof p->statedir, "%s/state", p->rundir);
    if (n < 0 || (size_t)n >= sizeof p->statedir - 64) {
        snprintf(err, errlen, "state directory path is too long");
        return -1;
    }
    nq_path_norm(p->statedir);
    return 0;
}
#else
static int rundir_fits(const char *base, unsigned uid, const char *grid, char *out, size_t outlen)
{
    int n = snprintf(out, outlen, "%s/nuq-%u/%s", base, uid, grid);
    size_t limit = sizeof(((struct sockaddr_un *)0)->sun_path);
    return n > 0 && (size_t)n < outlen && (size_t)n + strlen(LONGEST_SOCK) < limit;
}
#endif

static void grid_hash(const char *key, char out[9])
{
    uint64_t h = fnv1a64(key);
    snprintf(out, 9, "%08x", (unsigned)((h ^ (h >> 32)) & 0xffffffffu));
}

/* <path>/<leaf> into out; -1 if it does not fit. */
static int join(char *out, size_t len, const char *path, const char *leaf)
{
    int n = snprintf(out, len, "%s/%s", path, leaf);
    return n > 0 && (size_t)n < len ? 0 : -1;
}

int paths_init(nq_paths *p, const char *dir, const char *env, char *err, size_t errlen)
{
    memset(p, 0, sizeof *p);
    if (!dir || !*dir) dir = getenv("NUQ_DIR");
    if (!dir || !*dir) dir = ".";
    if (nq_realpath(dir, p->dir, sizeof p->dir) < 0) {
        snprintf(err, errlen, "%s: %s", dir, strerror(errno));
        return -1;
    }
    if (!env) env = getenv("NUQ_ENV");
    if (!env || !strcmp(env, "default") || !strcmp(env, "-")) env = "";
    /* The name becomes a directory's: no "." or "..", no hidden ones. */
    if (*env && (!valid_name(env) || env[0] == '.')) {
        snprintf(err, errlen, "invalid environment name '%s' (use 1-32 of A-Z a-z 0-9 _ . -, not starting with . or -)",
                 env);
        return -1;
    }
    snprintf(p->env, sizeof p->env, "%s", env);
    snprintf(p->work, sizeof p->work, "%s", p->dir);

    /* The default environment is keyed by the directory alone, a named one
     * by both. Named ones keep their state under the default one's. */
    char root[9];
    grid_hash(p->dir, root);
    if (*p->env) {
        sb_t key = {0};
        sb_addf(&key, "%s\n%s", p->dir, p->env);
        grid_hash(key.p, p->grid);
        sb_free(&key);
    } else {
        snprintf(p->grid, sizeof p->grid, "%s", root);
    }

#ifdef _WIN32
    if (win_dirs(p, root, err, errlen) < 0) return -1;
#else
    /* Unix socket paths are limited to ~104 bytes, so fall back to /tmp when
     * the preferred runtime directory is too deep. */
    unsigned uid = (unsigned)getuid();
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt || !rundir_fits(rt, uid, p->grid, p->rundir, sizeof p->rundir)) {
        if (!rundir_fits("/tmp", uid, p->grid, p->rundir, sizeof p->rundir)) {
            snprintf(err, errlen, "runtime directory path is too long");
            return -1;
        }
    }
    snprintf(p->rpc_url, sizeof p->rpc_url, "ipc://%s/rpc.sock", p->rundir);
    snprintf(p->ev_url, sizeof p->ev_url, "ipc://%s%s", p->rundir, LONGEST_SOCK);
    snprintf(p->lockfile, sizeof p->lockfile, "%s/daemon.lock", p->rundir);

    const char *state = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    int n;
    if (state && *state)
        n = snprintf(p->statedir, sizeof p->statedir, "%s/nuq/%s", state, root);
    else if (home && *home)
        n = snprintf(p->statedir, sizeof p->statedir, "%s/.local/state/nuq/%s", home, root);
    else
        n = snprintf(p->statedir, sizeof p->statedir, "%s/state", p->rundir);
    if (n < 0 || (size_t)n >= sizeof p->statedir - 64) {
        snprintf(err, errlen, "state directory path is too long");
        return -1;
    }
#endif
    /* Here statedir is still the default environment's. */
    if (join(p->envroot, sizeof p->envroot, p->statedir, "env") < 0) {
        snprintf(err, errlen, "state directory path is too long");
        return -1;
    }
    if (*p->env) {
        char own[PATH_MAX], file[PATH_MAX];
        if (join(own, sizeof own, p->envroot, p->env) < 0 || strlen(own) >= sizeof p->statedir - 16) {
            snprintf(err, errlen, "state directory path is too long");
            return -1;
        }
        snprintf(p->statedir, sizeof p->statedir, "%s", own);
        /* An environment may have a directory of its own (see `nuq env new`). */
        FILE *f = join(file, sizeof file, own, "workdir") == 0 ? fopen(file, "r") : NULL;
        if (f) {
            char line[PATH_MAX];
            if (fgets(line, sizeof line, f)) {
                line[strcspn(line, "\r\n")] = '\0';
                if (*line) snprintf(p->work, sizeof p->work, "%s", line);
            }
            fclose(f);
        }
    }
    snprintf(p->journal, sizeof p->journal, "%s/log.jsonl", p->statedir);
    snprintf(p->logfile, sizeof p->logfile, "%s/daemon.log", p->statedir);

    /* tmux session names may not contain '.' or ':'. */
    const char *base = strrchr(p->dir, '/');
    base = base && base[1] ? base + 1 : "root";
    char clean[41];
    size_t j = 0;
    for (const char *s = base; *s && j < sizeof clean - 1; s++) {
        unsigned char c = (unsigned char)*s;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '_' || c == '-';
        clean[j++] = ok ? (char)c : '_';
    }
    clean[j] = '\0';
    if (*p->env) {
        /* '.' is fine in an environment's name but not in a session's. */
        char envc[sizeof p->env];
        snprintf(envc, sizeof envc, "%s", p->env);
        for (char *s = envc; *s; s++)
            if (*s == '.') *s = '_';
        snprintf(p->session, sizeof p->session, "nq-%.24s-%s-%s", clean, envc, p->grid);
    } else {
        snprintf(p->session, sizeof p->session, "nq-%s-%s", clean, p->grid);
    }
    return 0;
}

void paths_self_args(const nq_paths *p, const char *self, av_t *av)
{
    av_add(av, self);
    av_add(av, "-C");
    av_add(av, p->dir);
    /* Always explicit: the command may run where $NUQ_ENV names another
     * environment, such as a pane of a tmux server that one started. */
    av_add(av, "-e");
    av_add(av, *p->env ? p->env : "default");
}

int paths_set_work(nq_paths *p, const char *work, char *err, size_t errlen)
{
    char file[PATH_MAX];
    if (!*p->env) {
        snprintf(err, errlen, "the default environment works in the grid's directory");
        return -1;
    }
    if (mkdir_p(p->statedir, 0700) < 0 || join(file, sizeof file, p->statedir, "workdir") < 0) {
        snprintf(err, errlen, "mkdir %s: %s", p->statedir, strerror(errno));
        return -1;
    }
    FILE *f = fopen(file, "w");
    if (!f || fprintf(f, "%s\n", work) < 0) {
        snprintf(err, errlen, "%s: %s", file, strerror(errno));
        if (f) fclose(f);
        return -1;
    }
    fclose(f);
    snprintf(p->work, sizeof p->work, "%s", work);
    return 0;
}

int paths_mkdirs(const nq_paths *p, char *err, size_t errlen)
{
#ifdef _WIN32
    /* Both live under the user's profile (or a directory the caller chose),
     * whose ACL already keeps other accounts out. */
    if (mkdir_p(p->rundir, 0700) < 0) {
        snprintf(err, errlen, "mkdir %s: %s", p->rundir, strerror(errno));
        return -1;
    }
#else
    /* <base>/nuq-<uid> must be ours and private: it holds the sockets. */
    char parent[sizeof p->rundir];
    snprintf(parent, sizeof parent, "%s", p->rundir);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = '\0';
    if (mkdir(parent, 0700) < 0 && errno != EEXIST) {
        snprintf(err, errlen, "mkdir %s: %s", parent, strerror(errno));
        return -1;
    }
    struct stat st;
    if (lstat(parent, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 077) != 0) {
        snprintf(err, errlen, "%s must be a private directory owned by you", parent);
        return -1;
    }
    if (mkdir(p->rundir, 0700) < 0 && errno != EEXIST) {
        snprintf(err, errlen, "mkdir %s: %s", p->rundir, strerror(errno));
        return -1;
    }
#endif
    if (mkdir_p(p->statedir, 0700) < 0) {
        snprintf(err, errlen, "mkdir %s: %s", p->statedir, strerror(errno));
        return -1;
    }
    return 0;
}
