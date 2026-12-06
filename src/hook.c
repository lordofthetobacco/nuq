#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "adapters.h"
#include "bus.h"
#include "cli.h"
#include "proto.h"
#include "util.h"

/* `nuq hook <agent> <event>` is what the agents' hook systems run. Pi has
 * extensions instead of hooks; nuq's own (pi_extension.ts) runs this too.
 *
 * Rules: it must be quick, it must never fail the agent (exit 0 and print
 * nothing on error), and it must do nothing when the broker is gone. The
 * one deliberate non-zero exit is the background waiter's "wake up" (2). */

#define HOOK_TIMEOUT_MS 500
/* Agents cap injected context (Claude: 10k characters), so messages are
 * handed over in batches and long bodies are cut with a pointer to
 * `nuq show`. Whatever is left stays in the inbox for the next hook. */
#define HOOK_BATCH_BYTES 6000
#define HOOK_BODY_BYTES 5000

/* What the agent sent this hook on stdin, or NULL. */
static const cJSON *g_in;

/* A request from this agent's hook. $NUQ_TOKEN (set by the pane wrapper)
 * ties it to this run of the agent, so hooks left over from an earlier run
 * with the same name are refused by the broker. */
static cJSON *agent_req(const nq_ctx *c, const char *op)
{
    cJSON *q = cli_req(op);
    cJSON_AddStringToObject(q, "name", c->me);
    const char *token = getenv("NUQ_TOKEN");
    if (token && *token) cJSON_AddStringToObject(q, "token", token);
    return q;
}

/* A "hook" request. Claude Code and Codex name the session's transcript file
 * in every hook's input; the broker keeps it for `nuq transcript`. */
static cJSON *hook_req(const nq_ctx *c)
{
    cJSON *q = agent_req(c, "hook");
    const char *transcript = jstr(g_in, "transcript_path");
    if (transcript && *transcript) cJSON_AddStringToObject(q, "transcript", transcript);
    return q;
}

/* One trip to the broker: optionally report a state, optionally collect
 * mail. Returns the formatted messages, or NULL if there are none. */
static char *exchange_with(const nq_ctx *c, const char *state, int drain, int claim, cJSON *extra)
{
    cJSON *q = hook_req(c);
    if (extra) {
        /* Move extra's fields into the request. */
        while (extra->child) {
            cJSON *item = cJSON_DetachItemViaPointer(extra, extra->child);
            cJSON_AddItemToObject(q, item->string, item);
        }
        cJSON_Delete(extra);
    }
    if (state) cJSON_AddStringToObject(q, "state", state);
    if (drain) {
        cJSON_AddBoolToObject(q, "drain", 1);
        cJSON_AddNumberToObject(q, "max", HOOK_BATCH_BYTES);
    }
    if (claim) cJSON_AddBoolToObject(q, "claim", 1);
    cJSON *r = cli_rpc(c, q, HOOK_TIMEOUT_MS);
    if (!r) return NULL;
    sb_t out = {0};
    const cJSON *msgs = cJSON_GetObjectItemCaseSensitive(r, "msgs");
    if (jbool(r, "ok") && cJSON_GetArraySize(msgs) > 0) {
        proto_fmt_msgs(&out, msgs, HOOK_BODY_BYTES);
        int left = (int)jnum(r, "left", 0);
        if (left > 0) sb_addf(&out, "\n\n(%d more waiting; they follow shortly)", left);
    }
    cJSON_Delete(r);
    return out.p;
}

static char *exchange(const nq_ctx *c, const char *state, int drain, int claim)
{
    return exchange_with(c, state, drain, claim, NULL);
}

/* The tool a PostToolUse event ran, and what it changed, for the stats. */
static cJSON *tool_activity(const cJSON *in)
{
    const char *tool = jstr(in, "tool_name");
    if (!tool) return NULL;
    cJSON *extra = cJSON_CreateObject();
    cJSON_AddStringToObject(extra, "tool", tool);
    cJSON *edits = cJSON_CreateArray();
    const cJSON *response = cJSON_GetObjectItemCaseSensitive(in, "tool_response");
    /* Devin reports a tool that failed, too: {"success": false}. */
    int failed = cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(response, "success"));
    if (!failed &&
        proto_edit_stats(tool, cJSON_GetObjectItemCaseSensitive(in, "tool_input"), response, edits) > 0)
        cJSON_AddItemToObject(extra, "edits", edits);
    else
        cJSON_Delete(edits);
    return extra;
}

static void print_json(cJSON *o)
{
    char *text = cJSON_PrintUnformatted(o);
    puts(text);
    free(text);
    cJSON_Delete(o);
}

/* {"hookSpecificOutput":{"hookEventName":...,"additionalContext":...}} is
 * understood by both Claude Code and Codex. */
static void emit_context(const char *event, const char *text)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *h = cJSON_AddObjectToObject(o, "hookSpecificOutput");
    cJSON_AddStringToObject(h, "hookEventName", event);
    cJSON_AddStringToObject(h, "additionalContext", text);
    print_json(o);
}

/* The introduction to the grid. Caller frees. */
static char *bootstrap_text(const nq_ctx *c)
{
    cJSON *ls = cli_rpc(c, cli_req("ls"), HOOK_TIMEOUT_MS);
    sb_t text = {0};
    adapter_bootstrap(&text, c->me, ls);
    cJSON_Delete(ls);
    return text.p;
}

static void emit_bootstrap(const nq_ctx *c, const char *event)
{
    char *text = bootstrap_text(c);
    emit_context(event, text);
    free(text);
}

static void emit_mail(const char *event, char *mail)
{
    if (!mail) return;
    sb_t text = {0};
    sb_addf(&text, "New nuq messages:\n\n%s", mail);
    emit_context(event, text.p);
    sb_free(&text);
    free(mail);
}

/* End of a turn: if mail (or a queued task) is waiting, keep the agent
 * going with it instead of letting it go idle. */
static void emit_stop(const nq_ctx *c)
{
    char *mail = exchange(c, "idle", 1, 1);
    if (!mail) return;
    sb_t text = {0};
    sb_addf(&text, "nuq messages arrived while you were working:\n\n%s", mail);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "decision", "block");
    cJSON_AddStringToObject(o, "reason", text.p);
    print_json(o);
    sb_free(&text);
    free(mail);
}

/* Runs as a background hook (Claude Code: "asyncRewake") for as long as the
 * agent sits idle. When mail arrives it prints it to stderr and exits 2,
 * which wakes the idle session with that text. Nothing is typed into the
 * pane. In every other case it exits 0 and wakes nobody:
 *   - a turn starts (that turn's own hooks deliver from then on),
 *   - the agent or the broker goes away. */
static int wait_for_mail(const nq_ctx *c)
{
    int sub = bus_sub_connect(c->p.ev_url);
    if (sub < 0) return 0;
    char prefix[64];
    snprintf(prefix, sizeof prefix, "to/%s ", c->me);
    bus_sub_add(sub, prefix);
    snprintf(prefix, sizeof prefix, "st/%s ", c->me);
    bus_sub_add(sub, prefix);

    uint64_t start = now_ms();
    int seen_idle = 0, rc = 0;
    for (;;) {
        cJSON *q = hook_req(c);
        cJSON_AddBoolToObject(q, "waiter", 1);
        cJSON *r = cli_rpc(c, q, 2000);
        if (!r || !jbool(r, "ok")) {
            cJSON_Delete(r);
            break;
        }
        const char *state = jstr(r, "state");
        int idle = state && !strcmp(state, "idle");
        int waiting = (int)jnum(r, "left", 0);
        cJSON_Delete(r);

        if (!idle) {
            /* This hook starts alongside the one that reports "idle", so
             * give that a moment before concluding a turn is running. */
            if (seen_idle || now_ms() - start > 5000) break;
            sleep_ms(200);
            continue;
        }
        seen_idle = 1;
        if (waiting > 0) {
            char *mail = exchange(c, "busy", 1, 0);
            if (mail) {
                fprintf(stderr, "nuq messages arrived:\n\n%s\n", mail);
                free(mail);
                rc = 2;
                break;
            }
        }
        /* Events are hints; check in again every few seconds regardless.
         * That also keeps the broker from pasting a wake line itself. */
        bus_set_rcvtimeo(sub, 5000);
        free(bus_recv(sub, 0, NULL));
    }
    bus_close(sub);
    return rc;
}

/* ---- permission requests ------------------------------------------------ */

#define ASK_DETAIL_BYTES 2000

/* What the agent wants to do, for whoever decides. Caller frees. */
static char *ask_detail(const cJSON *in)
{
    const cJSON *input = cJSON_GetObjectItemCaseSensitive(in, "tool_input");
    const char *command = jstr(input, "command"), *file = jstr(input, "file_path");
    const char *why = jstr(input, "description");
    sb_t out = {0};
    if (command)
        sb_adds(&out, command);
    else if (file)
        sb_adds(&out, file);
    else if (input && !cJSON_IsNull(input)) {
        char *text = cJSON_IsString(input) ? xstrdup(input->valuestring) : cJSON_PrintUnformatted(input);
        if (text) sb_adds(&out, text);
        free(text);
    }
    if (out.len > ASK_DETAIL_BYTES) {
        size_t keep = ASK_DETAIL_BYTES;
        while (keep > 0 && ((unsigned char)out.p[keep] & 0xC0) == 0x80) keep--;
        out.p[keep] = '\0';
        out.len = keep;
        sb_adds(&out, " [...]");
    }
    if (why && *why) sb_addf(&out, "%s(%s)", out.len ? "\n" : "", why);
    return out.p;
}

/* {"hookSpecificOutput":{"hookEventName":"PermissionRequest","decision":{...}}}
 * answers the request for Claude Code and for Codex. */
static void emit_decision(int allow, const char *by, const char *note)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *h = cJSON_AddObjectToObject(o, "hookSpecificOutput");
    cJSON_AddStringToObject(h, "hookEventName", "PermissionRequest");
    cJSON *dec = cJSON_AddObjectToObject(h, "decision");
    cJSON_AddStringToObject(dec, "behavior", allow ? "allow" : "deny");
    if (!allow) {
        sb_t msg = {0};
        sb_addf(&msg, "Refused by %s, who answers permission requests in this nuq grid", by ? by : "the main agent");
        if (note && *note) sb_addf(&msg, ": %s", note);
        cJSON_AddStringToObject(dec, "message", msg.p);
        sb_free(&msg);
    }
    print_json(o);
}

/* The agent is about to stop at a permission prompt. Unless it is the main
 * agent itself, the request first goes to the main agent, and this hook
 * waits up to $NUQ_APPROVAL_WAIT seconds for `nuq approve` or `nuq deny`.
 * Returns 1 if the request was answered. Otherwise nothing is printed and
 * the agent shows its prompt to the person, as it would without nuq. */
static int forward_permission(const nq_ctx *c, const cJSON *in)
{
    const char *w = getenv("NUQ_APPROVAL_WAIT"), *tool = jstr(in, "tool_name");
    int wait = w ? atoi(w) : 0;
    if (wait <= 0) return 0;
    /* These are questions for the person, not permissions. */
    if (tool && (!strcmp(tool, "AskUserQuestion") || !strcmp(tool, "ExitPlanMode"))) return 0;

    /* Subscribe before asking, so an answer that comes at once is not missed. */
    int sub = bus_sub_connect(c->p.ev_url);
    if (sub >= 0) {
        char prefix[64];
        snprintf(prefix, sizeof prefix, "ap/%s ", c->me);
        bus_sub_add(sub, prefix);
    }

    cJSON *q = agent_req(c, "ask");
    if (tool) cJSON_AddStringToObject(q, "tool", tool);
    char *detail = ask_detail(in);
    if (detail) cJSON_AddStringToObject(q, "detail", detail);
    free(detail);
    cJSON_AddNumberToObject(q, "wait", wait);
    cJSON *r = cli_rpc(c, q, 2000);
    double id = r && jbool(r, "ok") ? jnum(r, "id", 0) : 0;
    cJSON_Delete(r);

    int answered = 0;
    uint64_t deadline = now_ms() + (uint64_t)wait * 1000;
    while (id > 0) {
        uint64_t now = now_ms();
        q = agent_req(c, "ask_poll");
        cJSON_AddNumberToObject(q, "id", id);
        if (now >= deadline) cJSON_AddBoolToObject(q, "cancel", 1);
        r = cli_rpc(c, q, 2000);
        const char *decision = r ? jstr(r, "decision") : NULL;
        if (decision && (!strcmp(decision, "allow") || !strcmp(decision, "deny"))) {
            emit_decision(!strcmp(decision, "allow"), jstr(r, "by"), jstr(r, "note"));
            answered = 1;
        }
        int pending = decision && !strcmp(decision, "pending");
        cJSON_Delete(r);
        if (!pending) break;
        /* The broker stops trusting a request whose hook goes quiet, so
         * check in every two seconds whether or not an event arrives. */
        if (sub >= 0) {
            bus_set_rcvtimeo(sub, 2000);
            free(bus_recv(sub, 0, NULL));
        } else {
            sleep_ms(1000);
        }
    }
    if (sub >= 0) bus_close(sub);
    return answered;
}

/* ---- Cursor ------------------------------------------------------------ */

/* {"<key>": "<lead><text>"}, the flat reply Cursor's hooks give. Frees text. */
static void emit_cursor(const char *key, const char *lead, char *text)
{
    if (!text) return;
    sb_t all = {0};
    sb_addf(&all, "%s%s", lead, text);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, key, all.p);
    print_json(o);
    sb_free(&all);
    free(text);
}

/* Cursor's CLI has its own event names, input and replies. */
static int cursor_event(const nq_ctx *c, const char *event, const cJSON *in)
{
    if (!strcmp(event, "sessionStart")) {
        free(exchange(c, "idle", 0, 0));
        emit_cursor("additional_context", "", bootstrap_text(c));
    } else if (!strcmp(event, "beforeSubmitPrompt")) {
        /* This hook cannot add to the prompt, so the mail is left for the
         * next postToolUse or stop. */
        free(exchange(c, "busy", 0, 0));
    } else if (!strcmp(event, "postToolUse")) {
        /* Only the tool's name: its edits come with afterFileEdit. */
        const char *tool = jstr(in, "tool_name");
        cJSON *extra = cJSON_CreateObject();
        if (tool) cJSON_AddStringToObject(extra, "tool", tool);
        emit_cursor("additional_context", "New nuq messages:\n\n", exchange_with(c, "busy", 1, 0, extra));
    } else if (!strcmp(event, "afterFileEdit")) {
        /* {file_path, edits: [{old_string, new_string}]}: Claude's MultiEdit. */
        cJSON *extra = cJSON_CreateObject(), *edits = cJSON_CreateArray();
        proto_edit_stats("MultiEdit", in, NULL, edits);
        cJSON_AddItemToObject(extra, "edits", edits);
        free(exchange_with(c, NULL, 0, 0, extra));
    } else if (!strcmp(event, "stop")) {
        /* A turn that was interrupted or failed takes no follow-up; mail
         * that is waiting is then pasted to the idle agent instead. */
        const char *status = jstr(in, "status");
        if (status && strcmp(status, "completed"))
            free(exchange(c, "idle", 0, 0));
        else
            emit_cursor("followup_message", "nuq messages arrived while you were working:\n\n",
                        exchange(c, "idle", 1, 1));
    }
    return 0;
}

/* Claude Code and Codex use the same event names and the same JSON in both
 * directions for the events handled here. Devin reads Claude's format, and
 * the Pi extension speaks it too. */
static int hook_event(const nq_ctx *c, const char *agent, const char *event, const cJSON *in)
{
    /* Events raised inside a subagent belong to that subagent's context;
     * grid mail is for the main session. */
    int subagent = jstr(in, "agent_id") != NULL;

    if (!strcmp(event, "SessionStart")) {
        /* After a compaction the agent is still mid-turn. */
        const char *source = jstr(in, "source");
        free(exchange(c, source && !strcmp(source, "compact") ? NULL : "idle", 0, 0));
        emit_bootstrap(c, event);
    } else if (!strcmp(event, "UserPromptSubmit")) {
        emit_mail(event, exchange(c, "busy", 1, 0));
    } else if (!strcmp(event, "PostToolUse")) {
        /* A subagent's edits count, but its context is not where mail goes. */
        if (subagent) {
            cJSON *extra = tool_activity(in);
            if (extra) free(exchange_with(c, NULL, 0, 0, extra));
            return 0;
        }
        emit_mail(event, exchange_with(c, "busy", 1, 0, tool_activity(in)));
    } else if (!strcmp(event, "Stop")) {
        emit_stop(c);
    } else if (!strcmp(event, "Notification")) {
        const char *type = jstr(in, "notification_type");
        if (type && !strcmp(type, "permission_prompt")) free(exchange(c, "blocked", 0, 0));
    } else if (!strcmp(event, "PermissionRequest")) {
        /* Claude Code and Codex take an answer from this hook. */
        int decides = !strcmp(agent, "claude") || !strcmp(agent, "codex");
        if (decides && forward_permission(c, in))
            free(exchange(c, "busy", 0, 0));
        else
            free(exchange(c, "blocked", 0, 0));
    } else if (!strcmp(event, "Wait")) {
        return wait_for_mail(c);
    }
    return 0;
}

int cmd_hook(nq_ctx *c, int argc, char **argv)
{
    /* Outside a nuq pane these hooks have nothing to do. */
    if (argc < 2 || !getenv("NUQ_AGENT")) return 0;

    cJSON *in = NULL;
    if (!isatty(STDIN_FILENO)) {
#ifdef _WIN32
        _setmode(STDIN_FILENO, _O_BINARY);
#endif
        char *text = read_fd_all(STDIN_FILENO, 4 * 1024 * 1024, NULL);
        if (text) in = cJSON_Parse(text);
        free(text);
    }
    g_in = in;
    int rc = 0;
    if (!strcmp(argv[0], "claude") || !strcmp(argv[0], "codex") || !strcmp(argv[0], "pi") ||
        !strcmp(argv[0], "devin"))
        rc = hook_event(c, argv[0], argv[1], in);
    else if (!strcmp(argv[0], "cursor"))
        rc = cursor_event(c, argv[1], in);
    cJSON_Delete(in);
    fflush(stdout);
    return rc;
}
