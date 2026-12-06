#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define rmdir _rmdir
#else
#include <unistd.h>
#endif

#include "cli.h"
#include "daemon.h"
#include "util.h"

/* `nuq env`: the environments of a directory.
 *
 * A directory has one grid per environment. The default one has no name.
 * A named one (`nuq -e NAME <agent>`) is a second grid next to it, with its
 * own broker, queue, tmux session and agents, for work that has nothing to
 * do with what the first grid is busy with. Its agents start in the same
 * directory unless the environment was given one of its own, such as a git
 * worktree, with `nuq env new`.
 *
 * An environment exists once it has a state directory, which the first
 * agent started in it creates. */

static void collect(const char *name, void *arg)
{
    if (valid_name(name) && name[0] != '.') av_add((av_t *)arg, xstrdup(name));
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* The paths of environment `env` ("" for the default one) of c's directory. */
static void env_paths(const nq_ctx *c, const char *env, nq_ctx *out)
{
    char err[512];
    *out = *c;
    if (paths_init(&out->p, c->p.dir, *env ? env : "default", err, sizeof err) < 0) die("%s", err);
}

static void list_one(const nq_ctx *c, const char *env)
{
    nq_ctx e;
    env_paths(c, env, &e);
    int agents = 0, running = daemon_alive(&e.p);
    cJSON *r = running ? cli_rpc(&e, cli_req("ls"), 1500) : NULL;
    const cJSON *a;
    cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(r, "agents"))
    {
        if (jstr(a, "pane")) agents++;
    }
    cJSON_Delete(r);
    char count[16] = "-";
    if (running) snprintf(count, sizeof count, "%d", agents);
    printf("%c %-20s %-8s %-6s %s\n", !strcmp(c->p.env, env) ? '*' : ' ', *env ? env : "(default)",
           running ? "running" : "stopped", count, e.p.work);
}

static int env_list(const nq_ctx *c)
{
    av_t names = {0};
    nq_list_dir(c->p.envroot, collect, &names);
    if (names.n) qsort((void *)names.v, names.n, sizeof *names.v, by_name);
    printf("  %-20s %-8s %-6s %s\n", "ENVIRONMENT", "GRID", "AGENTS", "DIRECTORY");
    list_one(c, "");
    for (size_t i = 0; i < names.n; i++) {
        list_one(c, names.v[i]);
        free((char *)names.v[i]);
    }
    av_free(&names);
    return 0;
}

/* Runs git in the grid's directory; the first line of its output in out. */
static int git(const nq_ctx *c, sb_t *out, const char *const args[])
{
    av_t av = {0};
    av_add(&av, "git");
    av_add(&av, "-C");
    av_add(&av, c->p.dir);
    for (int i = 0; args[i]; i++) av_add(&av, args[i]);
    sb_t text = {0};
    int rc = run_cmd(av.v, NULL, 0, &text, RUN_MERGE_STDERR);
    av_free(&av);
    if (text.p) text.p[strcspn(text.p, "\r\n")] = '\0';
    if (out)
        *out = text;
    else
        sb_free(&text);
    return rc;
}

/* Keeps <dir>/.nuq out of `git status` without touching a tracked file. */
static void exclude_dot_nuq(const nq_ctx *c)
{
    sb_t rel = {0}, path = {0};
    const char *const args[] = {"rev-parse", "--git-path", "info/exclude", NULL};
    if (git(c, &rel, args) != 0 || !rel.p || !*rel.p) {
        sb_free(&rel);
        return;
    }
    if (nq_is_abs(rel.p))
        sb_adds(&path, rel.p);
    else
        sb_addf(&path, "%s/%s", c->p.dir, rel.p);
    sb_free(&rel);

    int present = 0;
    FILE *f = fopen(path.p, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (!strcmp(line, ".nuq/") || !strcmp(line, "/.nuq/") || !strcmp(line, ".nuq")) present = 1;
        }
        fclose(f);
    }
    if (!present && (f = fopen(path.p, "a"))) {
        fputs("\n# worktrees of nuq environments\n.nuq/\n", f);
        fclose(f);
    }
    sb_free(&path);
}

/* Creates a git worktree for the environment under <dir>/.nuq/worktrees and
 * puts the directory its agents start in into `work`: the worktree, or the
 * grid directory's own place inside it when the grid is not the repository's
 * top. */
static void make_worktree(const nq_ctx *c, const char *env, const char *branch, char *work, size_t len)
{
    sb_t prefix = {0}, out = {0}, tree = {0}, auto_branch = {0};
    const char *const show_prefix[] = {"rev-parse", "--show-prefix", NULL};
    if (git(c, &prefix, show_prefix) != 0) die("%s is not inside a git repository, so it has no worktrees", c->p.dir);

    sb_addf(&tree, "%s/.nuq/worktrees/%s", c->p.dir, env);
    struct stat st;
    if (stat(tree.p, &st) == 0) die("%s already exists", tree.p);
    sb_addf(&auto_branch, "nuq/%s", env);
    if (!branch) branch = auto_branch.p;

    /* A branch of that name may exist already; then it is checked out. */
    sb_t ref = {0};
    sb_addf(&ref, "refs/heads/%s", branch);
    const char *const have[] = {"show-ref", "--verify", "--quiet", ref.p, NULL};
    int exists = git(c, NULL, have) == 0;
    sb_free(&ref);
    const char *const add_new[] = {"worktree", "add", "-b", branch, tree.p, NULL};
    const char *const add_old[] = {"worktree", "add", tree.p, branch, NULL};
    if (git(c, &out, exists ? add_old : add_new) != 0)
        die("git worktree add failed: %s", out.p ? out.p : "(no output)");
    exclude_dot_nuq(c);

    size_t pl = prefix.p ? strlen(prefix.p) : 0;
    while (pl > 0 && prefix.p[pl - 1] == '/') prefix.p[--pl] = '\0';
    char joined[PATH_MAX];
    snprintf(joined, sizeof joined, "%s%s%s", tree.p, pl ? "/" : "", pl ? prefix.p : "");
    if (nq_realpath(joined, work, len) < 0) snprintf(work, len, "%s", tree.p);
    printf("git worktree %s on branch %s\n", tree.p, branch);
    sb_free(&prefix);
    sb_free(&out);
    sb_free(&tree);
    sb_free(&auto_branch);
}

static int env_new(const nq_ctx *c, int argc, char **argv)
{
    const char *name = NULL, *dir = NULL, *branch = NULL;
    int worktree = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--worktree")) {
            worktree = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-' && name) branch = argv[++i];
        } else if (!strcmp(argv[i], "--dir") && i + 1 < argc) {
            dir = argv[++i];
        } else if (!name && argv[i][0] != '-') {
            name = argv[i];
        } else {
            die("usage: nuq env new NAME [--worktree [BRANCH] | --dir PATH]");
        }
    }
    if (!name || (worktree && dir)) die("usage: nuq env new NAME [--worktree [BRANCH] | --dir PATH]");
    if (!valid_name(name) || name[0] == '.' || !strcmp(name, "default"))
        die("invalid environment name '%s' (use 1-32 of A-Z a-z 0-9 _ . -)", name);

    nq_ctx e;
    char err[512], work[PATH_MAX] = "";
    env_paths(c, name, &e);
    if (daemon_alive(&e.p)) die("environment %s is running; stop it first with: nuq -e %s nuke", name, name);
    struct stat st;
    int existed = stat(e.p.statedir, &st) == 0;
    if (existed && (worktree || dir) && strcmp(e.p.work, e.p.dir))
        die("environment %s already works in %s (nuq env rm %s forgets it)", name, e.p.work, name);

    if (dir) {
        if (nq_realpath(dir, work, sizeof work) < 0) die("%s: %s", dir, strerror(errno));
    } else if (worktree) {
        make_worktree(c, name, branch, work, sizeof work);
    }
    if (mkdir_p(e.p.statedir, 0700) < 0) die("mkdir %s: %s", e.p.statedir, strerror(errno));
    if (work[0] && paths_set_work(&e.p, work, err, sizeof err) < 0) die("%s", err);

    printf("environment %s %s; its agents start in %s\n", name, existed ? "updated" : "created", e.p.work);
    printf("start one with: nuq -e %s <agent>     its UI: nuq -e %s\n", name, name);
    return 0;
}

static void remove_in(const char *name, void *arg)
{
    sb_t path = {0};
    sb_addf(&path, "%s/%s", (const char *)arg, name);
    remove(path.p);
    sb_free(&path);
}

static int env_rm(const nq_ctx *c, int argc, char **argv)
{
    if (argc != 1) die("usage: nuq env rm NAME");
    const char *name = argv[0];
    if (!valid_name(name) || !strcmp(name, "default")) die("'%s' is not an environment that can be removed", name);
    nq_ctx e;
    env_paths(c, name, &e);
    struct stat st;
    if (stat(e.p.statedir, &st) != 0) die("no environment named '%s' (see: nuq env)", name);

    if (daemon_alive(&e.p)) {
        cJSON_Delete(cli_rpc(&e, cli_req("nuke"), 3000));
        for (int i = 0; i < 60 && daemon_alive(&e.p); i++) sleep_ms(50);
        if (daemon_alive(&e.p)) die("environment %s did not stop", name);
    }
    /* Its queue, journal and log go; its directory is not nuq's to delete. */
    nq_list_dir(e.p.statedir, remove_in, e.p.statedir);
    if (rmdir(e.p.statedir) != 0) die("cannot remove %s: %s", e.p.statedir, strerror(errno));
    printf("environment %s removed\n", name);
    if (strcmp(e.p.work, e.p.dir))
        printf("its directory was left as it is: %s\n  (a git worktree goes with: git worktree remove %s)\n",
               e.p.work, e.p.work);
    return 0;
}

int cmd_env(nq_ctx *c, int argc, char **argv)
{
    if (argc == 0 || !strcmp(argv[0], "ls") || !strcmp(argv[0], "list")) return env_list(c);
    if (!strcmp(argv[0], "new") || !strcmp(argv[0], "add")) return env_new(c, argc - 1, argv + 1);
    if (!strcmp(argv[0], "rm") || !strcmp(argv[0], "remove")) return env_rm(c, argc - 1, argv + 1);
    die("usage: nuq env [ls] | env new NAME [--worktree [BRANCH] | --dir PATH] | env rm NAME");
}
