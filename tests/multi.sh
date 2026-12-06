# More than one agent and more than one grid: the main agent answering the
# others' permission requests, reading another agent's transcript, and
# environments (a second grid in the same directory). The agents are fakes;
# the test plays their hook systems, as hooks.sh does.
. "$(dirname "$0")/lib.sh"

: "${FAKE_TUI:?}" "${FAKE_AGENT:?}"
if ! command -v tmux >/dev/null 2>&1; then
    echo "tmux is not installed; skipping"
    exit 77
fi

mkdir -p "$T/bin"
cp "$FAKE_TUI" "$T/bin/claude$EXE"
cp "$FAKE_TUI" "$T/bin/codex$EXE"
if [ -n "$NQ_WIN" ]; then
    PATH="$(cygpath -u "$T")/bin:$PATH"
else
    PATH="$T/bin:$PATH"
fi
export PATH

tm() {
    tmux -L "$NUQ_TMUX_SOCKET" "$@"
}

# The environments' brokers go before the shared cleanup removes their state.
stop_envs() {
    "$NQ" -e side nuke >/dev/null 2>&1
    "$NQ" -e wt nuke >/dev/null 2>&1
    cleanup
}
trap stop_envs EXIT

# claude_hook EVENT [JSON] / codex_hook EVENT [JSON]: what each agent would
# run in its pane. $WAIT is how long its permission requests wait.
WAIT=20
claude_hook() {
    printf '%s' "${2:-{\}}" | as claude-1 env NUQ_APPROVAL_WAIT="$WAIT" "$NQ" hook claude "$1"
}
codex_hook() {
    printf '%s' "${2:-{\}}" | as codex-1 env NUQ_APPROVAL_WAIT="$WAIT" "$NQ" hook codex "$1"
}

state_of() {
    "$NQ" ls | awk -v n="$1" '$1 == n { print $3 }'
}

# The id of the one permission request that is waiting.
ask_id() {
    "$NQ" asks | sed -n 's/^#\([0-9]*\) .*/\1/p' | head -1
}

# The tmux server keeps the environment it was started with and hands it to
# every pane. Here that names an environment, as it would had `nuq -e side`
# started the server; agents of the default grid must not end up there.
# (env, not an assignment before tm: before a function, sh keeps those.)
env NUQ_ENV=side tmux -L "$NUQ_TMUX_SOCKET" new-session -d -s keep -x 200 -y 50 "$FAKE_TUI" ||
    fail "starting the tmux server"

step "the first agent is the main one; both learn who answers permission requests"
"$NQ" claude </dev/null >/dev/null || fail "launching claude"
"$NQ" codex </dev/null >/dev/null || fail "launching codex"
waitfor '[ "$("$NQ" ls | grep -c "%")" = 2 ]' "both agents to register"
out=$(claude_hook SessionStart '{"source":"startup"}')
has "$out" "You are the main agent of this grid"
has "$out" "nuq approve ID"
out=$(codex_hook SessionStart '{"source":"startup"}')
has "$out" "claude-1 is the main agent of this grid"
hasnt "$out" "You are the main agent"

step "claude gets a permission hook that may wait; codex runs without its sandbox"
settings=$(find "$T/run" -name 'claude-claude-1.json')
grep -q '"PermissionRequest"' "$settings" || fail "settings lack a PermissionRequest hook"
grep -q '"timeout":[[:space:]]*150' "$settings" || fail "the permission hook should get 150 seconds"
grep -q 'Bash(nuq approve:\*)' "$settings" || fail "nuq approve is not pre-approved"
args=$(proc_args | grep "^$T/bin/codex ")
has "$args" 'sandbox_mode="danger-full-access"' "codex arguments"
has "$args" 'approval_policy="never"' "codex arguments"
hasnt "$args" 'sandbox_mode="workspace-write"' "codex arguments"
has "$args" "hook codex PermissionRequest" "codex arguments"

step "a request from another agent goes to the main agent, who allows it"
REQ='{"tool_name":"Bash","tool_input":{"command":"rm -rf build","description":"Clean the build tree"}}'
codex_hook PermissionRequest "$REQ" >"$T/ask.out" &
waitfor '"$NQ" asks | grep -q "rm -rf build"' "the request to be waiting"
[ "$(state_of codex-1)" = blocked ] || fail "expected codex-1 blocked while it waits"
has "$("$NQ" asks)" "codex-1 asks permission to use Bash"
id=$(ask_id)
out=$(claude_hook PostToolUse '{"tool_name":"Read"}')
has "$out" 'kind=\"ask\"'
has "$out" "rm -rf build"
has "$out" "Clean the build tree"
has "$out" "nuq approve $id"
out=$(as codex-1 "$NQ" approve "$id" 2>&1) && fail "an agent approved its own request"
has "$out" "for claude-1 (the main agent) or a person"
has "$(as claude-1 "$NQ" approve "$id")" "request #$id of codex-1 approved"
wait
has "$(cat "$T/ask.out")" '"hookEventName":"PermissionRequest"'
has "$(cat "$T/ask.out")" '"behavior":"allow"'
[ "$(state_of codex-1)" = busy ] || fail "expected codex-1 busy once allowed"
has "$("$NQ" asks)" "no permission requests are waiting"
out=$(as claude-1 "$NQ" approve "$id" 2>&1) && fail "a request was answered twice"
has "$out" "already approved by claude-1"

step "a person can refuse one, and the reason reaches the agent"
codex_hook PermissionRequest '{"tool_name":"apply_patch","tool_input":{"command":"*** Delete File: a.c"}}' >"$T/ask.out" &
waitfor '"$NQ" asks | grep -q "Delete File"' "the second request"
id=$(ask_id)
as dana "$NQ" deny "$id" -m keep that file >/dev/null || fail "deny"
wait
has "$(cat "$T/ask.out")" '"behavior":"deny"'
has "$(cat "$T/ask.out")" "Refused by dana"
has "$(cat "$T/ask.out")" "keep that file"

step "an unanswered request falls back to the agent's own prompt"
WAIT=2
codex_hook PermissionRequest "$REQ" >"$T/ask.out" &
waitfor '"$NQ" asks | grep -q "rm -rf build"' "the third request"
late=$(ask_id)
wait
WAIT=20
[ -s "$T/ask.out" ] && fail "a request nobody answered should print nothing, got: $(cat "$T/ask.out")"
[ "$(state_of codex-1)" = blocked ] || fail "expected codex-1 blocked at its own prompt"
has "$("$NQ" asks)" "no permission requests are waiting"
out=$(as claude-1 "$NQ" approve "$late" 2>&1) && fail "a timed-out request was approved"
has "$out" "no longer waiting"

step "the main agent's own requests, and questions for the person, are not forwarded"
out=$(claude_hook PermissionRequest "$REQ")
[ -z "$out" ] || fail "the main agent's request should go to the person"
[ "$(state_of claude-1)" = blocked ] || fail "expected claude-1 blocked"
out=$(codex_hook PermissionRequest '{"tool_name":"AskUserQuestion","tool_input":{}}')
[ -z "$out" ] || fail "AskUserQuestion is for the person"
has "$("$NQ" asks)" "no permission requests are waiting"
claude_hook PostToolUse '{}' >/dev/null

step "an agent's transcript can be read by the others"
out=$("$NQ" transcript codex-1)
has "$out" "reported no transcript file"
has "$out" "fake tui ready"
cat >"$T/codex.jsonl" <<'EOF'
{"type":"session_meta","payload":{"id":"x"}}
{"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"fix the parser"}]}}
{"type":"response_item","payload":{"type":"function_call","name":"shell","arguments":"{\"command\":[\"ls\"]}"}}
{"type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":"The parser is fixed."}]}}
EOF
codex_hook UserPromptSubmit "{\"transcript_path\":\"$T/codex.jsonl\"}" >/dev/null
[ "$("$NQ" transcript codex-1 --path)" = "$T/codex.jsonl" ] || fail "the transcript path was not recorded"
out=$("$NQ" transcript codex-1)
has "$out" "[user] fix the parser"
has "$out" "[tool] shell: {"
has "$out" "[assistant] The parser is fixed."
cat >"$T/claude.jsonl" <<'EOF'
{"type":"user","message":{"role":"user","content":"add a test"}}
{"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"Running the suite."},{"type":"tool_use","name":"Bash","input":{"command":"ctest"}}]}}
{"type":"user","isSidechain":true,"message":{"role":"user","content":"inside a subagent"}}
{"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"All green."}]}}
EOF
claude_hook UserPromptSubmit "{\"transcript_path\":\"$T/claude.jsonl\"}" >/dev/null
out=$("$NQ" transcript claude-1 -n 2)
has "$out" "[tool] Bash: ctest"
has "$out" "[assistant] All green."
hasnt "$out" "add a test"
hasnt "$("$NQ" transcript claude-1)" "inside a subagent"

step "an environment is a second grid in the same directory"
out=$("$NQ" -e side codex </dev/null) || fail "launching in an environment: $out"
has "$out" "codex-1 started in pane"
has "$out" "(environment side)"
waitfor '"$NQ" -e side ls | grep "^codex-1" | grep -q "%"' "side's codex-1 to register"
[ "$(tm list-sessions | grep -c '^nq-')" = 2 ] || fail "expected a tmux session per environment"
[ "$("$NQ" -e side ls | grep -c "%")" = 1 ] || fail "side should hold one agent"
[ "$("$NQ" ls | grep -c "%")" = 2 ] || fail "the default grid should still hold two agents"
out=$(as dana "$NQ" -e side send @claude-1 -- wrong grid 2>&1) && fail "a message crossed environments"
has "$out" "no agent named 'claude-1'"
out=$(printf '{"source":"startup"}' | as codex-1 env NUQ_ENV=side "$NQ" hook codex SessionStart)
has "$out" 'the environment \"side\"'
has "$out" "You are the main agent of this grid"
out=$("$NQ" env)
has "$out" "(default)"
has "$(printf '%s\n' "$out" | grep ' side ')" "running"
has "$(NUQ_ENV=side "$NQ" env | grep ' side ')" "* side"
has "$(NUQ_ENV=side "$NQ" -e default ls)" "claude-1"

step "what runs in an environment's pane acts on that environment"
if [ -z "$NQ_WIN" ]; then
    "$NQ" -e side -n probe run sh -c 'echo "env=$NUQ_ENV agent=$NUQ_AGENT"; sleep 60' </dev/null >/dev/null ||
        fail "launching the probe"
    waitfor '"$NQ" -e side ls | grep "^probe" | grep -q "%"' "the probe to register"
    pane=$("$NQ" -e side ls | awk '$1 == "probe" { print $6 }')
    waitfor 'tm capture-pane -p -t "$pane" | grep -q "env=side agent=probe"' "the probe to print its environment"
    "$NQ" -e side kill probe >/dev/null
fi

step "an environment can have a git worktree of its own"
if command -v git >/dev/null 2>&1; then
    git init -q . && git -c user.name=t -c user.email=t@example.com commit -q --allow-empty -m first ||
        fail "git init"
    out=$("$NQ" env new wt --worktree) || fail "env new --worktree: $out"
    has "$out" "environment wt created"
    [ -d "$PROJ/.nuq/worktrees/wt" ] || fail "no worktree was created"
    has "$(git worktree list)" ".nuq/worktrees/wt"
    has "$(git branch --list 'nuq/wt')" "nuq/wt"
    hasnt "$(git status --short)" ".nuq" "git status"
    has "$("$NQ" env | grep ' wt ')" ".nuq/worktrees/wt"
    : >"$FAKE_AGENT_LOG"
    "$NQ" -e wt --inject -n w1 "$FAKE_AGENT" </dev/null >/dev/null || fail "launching in the worktree"
    waitfor '"$NQ" -e wt ls | grep "^w1" | grep -q "%"' "w1 to register"
    pane=$("$NQ" -e wt ls | awk '$1 == "w1" { print $6 }')
    waitfor 'tm capture-pane -p -J -t "$pane" | tr -d "\n" | grep -q "worktrees/wt"' "w1 to start in the worktree"
    has "$("$NQ" -e wt dash --once)" "environment wt"
    out=$("$NQ" env new wt --dir "$T" 2>&1) && fail "a running environment was changed"
    has "$out" "is running"
fi

step "removing an environment stops its grid and leaves the others"
has "$("$NQ" env rm side)" "environment side removed"
hasnt "$("$NQ" env)" " side "
out=$("$NQ" -e side ls 2>&1) && fail "side should be gone"
has "$out" "no grid is running"
has "$out" "environment side"
[ "$("$NQ" ls | grep -c "%")" = 2 ] || fail "the default grid should be untouched"
out=$("$NQ" env rm default 2>&1) && fail "the default environment was removed"
for bad in 'bad/name' '..' '.hidden'; do
    out=$("$NQ" -e "$bad" ls 2>&1) && fail "the environment name $bad was accepted"
    has "$out" "invalid environment name"
done

echo "multi: ok"
