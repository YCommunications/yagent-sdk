// The hooks under test target Pi/OpenCode runtimes and use `node:` specifiers
// and optional chaining, which need Node.js 14.18+. Exit with the CTest
// SKIP_RETURN_CODE on older system Node (e.g. Ubuntu 22.04 ships 12.x).
const [nodeMajor, nodeMinor] = process.versions.node.split(".").map(Number);
if (nodeMajor < 14 || (nodeMajor === 14 && nodeMinor < 18)) {
  console.log(`Skipping: Node.js ${process.version} is too old for the profile hooks (needs 14.18+)`);
  process.exit(77);
}

const assert = require("node:assert/strict");
const { spawn, spawnSync } = require("node:child_process");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const vm = require("node:vm");

// y-run, the profiles directory, and test_y_run (its `--ask-sink` receives the
// hooks' answers: Node.js cannot listen on a Unix socket on Windows).
const [binary, profiles, testBinary] = process.argv.slice(2);
const maxAnswerBytes = 10 * 1024 * 1024;
let messageCount = 0;
let answers = () => 0; // how many the sink has received

// OpenCode's plugin as y-run writes it, over a client whose session holds
// what `messages()` returns then.
async function opencodePlugin(messages) {
  const profile = JSON.parse(fs.readFileSync(path.join(profiles, "opencode.json"), "utf8"));
  const source = Object.values(profile.launch.files)[0].lines.join("\n");
  const pluginModule = await import(`data:text/javascript;base64,${Buffer.from(source).toString("base64")}`);
  return pluginModule.YRunAnswers({
    client: {
      session: {
        get: async () => ({ data: {} }),
        messages: async () => ({ data: messages() }),
      },
    },
  });
}

async function emit(name, text, error = "", aborted = false) {
  const profile = JSON.parse(fs.readFileSync(path.join(profiles, `${name}.json`), "utf8"));
  if (name === "copilot") {
    const { manifest, hooks } = profile.launch.files;
    assert.equal(manifest.json.hooks, "./" + hooks.name);
    const command = hooks.json.hooks.agentStop[0];
    assert.equal(command.bash, '"$YRUN_BIN" hook --copilot');
    assert.equal(command.powershell, "& $env:YRUN_BIN hook --copilot");
    const sessionId = "test-session";
    const dir = path.join(path.dirname(process.env.YRUN_SOCKET), sessionId);
    fs.mkdirSync(dir, { recursive: true });
    const transcriptPath = path.join(dir, "events.jsonl");
    const event = { sessionId, transcriptPath, timestamp: 1797536543508, stopReason: "end_turn" };
    const turn = (turnId, content, timestamp) => [
      { type: "assistant.message", data: { turnId, content, toolRequests: [] } },
      { type: "assistant.turn_end", data: { turnId } },
      { type: "hook.start", data: { hookType: "agentStop", input: { sessionId, timestamp } } },
    ].map((row) => JSON.stringify(row) + "\n").join("");
    // An interrupted turn has no final answer. The last completed turn
    // must not be forwarded in its place.
    const hook = spawn(binary, ["hook", "--copilot"], { stdio: ["pipe", "inherit", "inherit"] });
    const closed = new Promise((resolve, reject) => {
      hook.once("close", resolve);
      hook.once("error", reject);
    });
    hook.stdin.end(JSON.stringify(aborted ? { ...event, stopReason: "abort" } : event));
    if (!aborted) {
      // Copilot can start the hook before creating or flushing the log.
      await new Promise((resolve) => setTimeout(resolve, 100));
      fs.writeFileSync(transcriptPath, turn("0", "previous answer", event.timestamp - 1));
      await new Promise((resolve) => setTimeout(resolve, 100));
      fs.appendFileSync(transcriptPath, turn("1", text, event.timestamp));
    }
    assert.equal(await closed, 0);
    return;
  }
  if (name === "agy") {
    const { PreInvocation, Stop } = profile.launch.files.hooks.json["y-remote"];
    assert.equal(PreInvocation[0].command, '"{y-run}" hook --agy-step');
    assert.equal(Stop[0].command, '"{y-run}" hook --agy --error error');
    const id = `agy-${++messageCount}`;
    const dir = path.join(path.dirname(process.env.YRUN_SOCKET), id, ".system_generated", "logs");
    fs.mkdirSync(dir, { recursive: true });
    const transcriptPath = path.join(dir, "transcript_full.jsonl");
    let steps = 0;
    const lines = (...records) => records.map((r) => JSON.stringify({ step_index: steps++, status: "DONE", ...r }) + "\n").join("");
    const user = (content) => ({
      source: "USER_EXPLICIT", type: "USER_INPUT", content: `<USER_REQUEST>\n${content}\n</USER_REQUEST>`,
    });
    const model = (content, ...tools) => ({
      source: "MODEL", type: "PLANNER_RESPONSE", content, ...(tools.length ? { tool_calls: tools } : {}),
    });
    const hook = (args, event) => new Promise((resolve, reject) => {
      const child = spawn(binary, ["hook", ...args], { stdio: ["pipe", "pipe", "ignore"] });
      let out = "";
      child.stdout.on("data", (d) => { out += d; });
      child.once("error", reject);
      child.once("close", (code) => {
        assert.equal(code, 0);
        assert.deepEqual(JSON.parse(out), {});
        resolve();
      });
      child.stdin.end(JSON.stringify({
        conversationId: id, rootConversationId: id, transcriptPath, lastUserInput: "continue", ...event,
      }));
    });
    const call = (initialNumSteps, event) => hook(["--agy-step"], { invocationNum: 0, initialNumSteps, ...event });
    const stop = (event) => hook(["--agy", "--error", "error"], { terminationReason: "NO_TOOL_CALL", error: "", ...event });
    fs.writeFileSync(transcriptPath, lines(user("continue"), model("previous answer")));
    if (aborted) {
      await call(1);
      return stop({ terminationReason: "USER_CANCELED" });
    }
    // The same prompt again, and the turn never reaches the transcript.
    const before = answers();
    await call(3);
    await stop();
    // Nothing said where the turn starts: that number was the last turn's, and
    // a subagent's is not ours.
    await call(1, { rootConversationId: "another" });
    await stop({ rootConversationId: "another" });
    await stop();
    await new Promise((resolve) => setTimeout(resolve, 100));
    assert.equal(answers(), before);
    // The turn is written while the hook already waits for it. Of its two
    // model calls only the second one's reply is the answer.
    await call(3);
    const turn = lines(user("continue"), model("Let me look.", { name: "read_file" }),
      { source: "MODEL", type: "GENERIC", content: "file text" });
    await call(5);
    const done = stop();
    await new Promise((resolve) => setTimeout(resolve, 100));
    fs.appendFileSync(transcriptPath, turn);
    await new Promise((resolve) => setTimeout(resolve, 100));
    fs.appendFileSync(transcriptPath, lines(model(text), { source: "SYSTEM", type: "NOTE", content: "saved" }));
    return done;
  }
  if (name === "codex") {
    const config = profile.launch.args.find((s) => s.startsWith("notify="));
    const [exe, ...args] = JSON.parse(config.slice(7).replace("{y-run:json}", () => JSON.stringify(binary)));
    const notify = (type, prompt, answer) => {
      const event = { type, "input-messages": [prompt], "last-assistant-message": answer };
      const result = spawnSync(exe, [...args, JSON.stringify(event)], { encoding: "utf8", timeout: 10000 });
      assert.ifError(result.error);
      assert.equal(result.status, 0);
      assert.equal(result.stderr, "");
    };
    // Codex 0.178 also notifies for its hidden title-generation thread.
    // Only the final call may reach the sink.
    notify("agent-turn-complete", "Generate a concise, single-line task title of at most 36 characters", "A title");
    notify("other", "review this", "not an answer");
    notify("agent-turn-complete", "review this", text);
    return;
  }
  const source = Object.values(profile.launch.files)[0].lines.join("\n");
  if (name === "pi") {
    const module = { exports: {} };
    vm.runInNewContext(source, { module, require, process, console });
    const handlers = {};
    module.exports({ on: (event, handler) => { handlers[event] = handler; } });
    handlers.agent_end({
      messages: [{
        role: "assistant",
        stopReason: aborted ? "aborted" : error ? "error" : "stop",
        errorMessage: error,
        content: [{ type: "text", text }],
      }],
    });
    handlers.agent_settled({ aborted });
  } else {
    const id = `a${++messageCount}`;
    const plugin = await opencodePlugin(() => [{
      info: { role: "assistant", id, error: aborted ? { name: "MessageAbortedError" } : undefined },
      parts: [{ type: "text", text }],
    }]);
    await plugin.event({ event: { type: "session.idle", properties: { sessionID: "test" } } });
  }
}

// `y-run mcp` inside a run that has ended: neither a running agent of its
// default name nor a one-off agent takes the request.
async function mcpKeepsToItsRun(dir) {
  const { YRUN_SOCKET, ...env } = process.env;
  const child = spawn(binary, ["mcp"], {
    stdio: ["pipe", "pipe", "inherit"],
    env: {
      ...env, YRUN_SOCKET: path.join(dir, "ended.sock"), YAGENT_BIN: path.join(dir, "no-yagent"),
      XDG_RUNTIME_DIR: dir, TMPDIR: dir,
    },
  });
  const closed = new Promise((resolve) => child.once("close", resolve));
  let out = "";
  const answer = new Promise((resolve, reject) => {
    child.once("error", reject);
    child.once("close", () => reject(new Error(`y-run mcp ended without an answer: ${out}`)));
    child.stdout.on("data", (chunk) => {
      out += chunk;
      if (out.includes("\n"))
        resolve(JSON.parse(out.slice(0, out.indexOf("\n"))));
    });
  });
  child.stdin.write(JSON.stringify({
    jsonrpc: "2.0", id: 1, method: "tools/call", params: { name: "notify_human", arguments: { text: "hi" } },
  }) + "\n");
  const reply = JSON.stringify(await answer);
  child.stdin.end();
  await closed;
  assert.match(reply, /unavailable/);
  assert.match(reply, /has ended/);
}

async function main() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "y-run-hooks-"));
  const socket = path.join(dir, "hook.sock");
  const requests = [];
  answers = () => requests.length;
  let pending;
  // The sink prints "ready", then each request it answered as one JSON line.
  const sink = spawn(testBinary, ["--ask-sink", socket], { stdio: ["pipe", "pipe", "inherit"] });
  const sinkClosed = new Promise((resolve) => sink.once("close", resolve));
  sink.stdin.on("error", () => { }); // a sink that died early: its exit is the report
  let onReady;
  const ready = new Promise((resolve, reject) => {
    onReady = resolve;
    sink.once("error", reject);
    sink.once("exit", (code) => reject(new Error(`ask sink exited with ${code} before listening`)));
  });
  const onLine = (line) => {
    if (line === "ready")
      return onReady();
    const request = JSON.parse(line);
    requests.push(request);
    if (pending) {
      const resolve = pending;
      pending = undefined;
      resolve(request);
    }
  };
  let partial = [];
  sink.stdout.on("data", (chunk) => {
    let start = 0;
    for (let nl; (nl = chunk.indexOf(10, start)) >= 0; start = nl + 1) {
      partial.push(chunk.subarray(start, nl));
      onLine(Buffer.concat(partial).toString("utf8").trim());
      partial = [];
    }
    if (start < chunk.length)
      partial.push(chunk.subarray(start));
  });
  try {
    await ready;
  } catch (error) {
    fs.rmSync(dir, { recursive: true, force: true });
    throw error;
  }
  process.env.YRUN_BIN = binary;
  process.env.YRUN_SOCKET = socket;
  try {
    for (const [name, text] of [
      ["codex", "**Review**\n\nTests passed ✓"],
      ["copilot", "Answer across several reads ✓\n".repeat(2400)],
      ["agy", "Short reply"],
      ["agy", "Answer across several reads ✓\n".repeat(9000)],
      ["pi", 'small "quoted" answer\nwith a backslash: \\'],
      ["opencode", "large-answer\n".repeat(100000)],
      ["pi", '"'.repeat(maxAnswerBytes)],
    ]) {
      const received = new Promise((resolve) => { pending = resolve; });
      let timer;
      try {
        await emit(name, text);
        const request = await Promise.race([
          received,
          new Promise((_, reject) => {
            timer = setTimeout(() => reject(new Error(`${name}: hook did not forward its answer`)), 30000);
          }),
        ]);
        assert.equal(request.v, "ask/1");
        assert.equal(request.op, "answer");
        assert.equal(request.text, text);
      } finally {
        clearTimeout(timer);
      }
    }
    await mcpKeepsToItsRun(dir);
    const count = requests.length;
    await emit("copilot", "interrupted", "", true);
    await emit("agy", "interrupted", "", true);
    await emit("pi", "interrupted", "", true);
    await emit("opencode", "interrupted", "", true);
    await new Promise((resolve) => setTimeout(resolve, 100));
    assert.equal(requests.length, count);

    // OpenCode forwards each reply once, and only as the answer to the prompt
    // it follows: an idle that comes again, or after a new prompt with no
    // reply yet, forwards nothing.
    const transcript = [
      { info: { role: "user", id: "u1" }, parts: [{ type: "text", text: "first question" }] },
      { info: { role: "assistant", id: "r1", parentID: "u1" }, parts: [{ type: "text", text: "first answer" }] },
    ];
    const turns = await opencodePlugin(() => transcript);
    const idle = () => turns.event({ event: { type: "session.idle", properties: { sessionID: "turns" } } });
    const forwarded = async (expected) => {
      const received = new Promise((resolve) => { pending = resolve; });
      let timer;
      try {
        await idle();
        const request = await Promise.race([
          received,
          new Promise((_, reject) => {
            timer = setTimeout(() => reject(new Error(`opencode: "${expected}" was not forwarded`)), 30000);
          }),
        ]);
        assert.equal(request.text, expected);
      } finally {
        clearTimeout(timer);
        pending = undefined;
      }
    };
    await forwarded("first answer");
    const answered = requests.length;
    await idle();
    transcript.push({ info: { role: "user", id: "u2" }, parts: [{ type: "text", text: "second question" }] });
    await idle();
    await new Promise((resolve) => setTimeout(resolve, 300));
    assert.equal(requests.length, answered);
    transcript.push({ info: { role: "assistant", id: "r2", parentID: "u2" }, parts: [{ type: "text", text: "second answer" }] });
    await forwarded("second answer");
    const count2 = requests.length;

    for (const [index, event] of [
      { text: "X".repeat(maxAnswerBytes + 1) },
      { text: "X".repeat(maxAnswerBytes - 1), error: "xx" },
    ].entries()) {
      // The event reaches the hook's stdin from a file, not as spawnSync's
      // `input`: writing a large `input` can deadlock spawnSync itself (macOS,
      // Node 26 — about 1 run in 150 with plain `cat` as the child: the child
      // has drained the pipe and waits in read(), Node waits in kevent for a
      // writability event that never comes). The hooks above use an async
      // spawn, which does not stall.
      const eventFile = path.join(dir, `event-${index}.json`);
      fs.writeFileSync(eventFile, JSON.stringify(event));
      const stdin = fs.openSync(eventFile, "r");
      let result;
      try {
        result = spawnSync(binary, ["hook", "--text", "text", "--error", "error"], {
          stdio: [stdin, "pipe", "pipe"],
          encoding: "utf8",
          timeout: 30000,
        });
      } finally {
        fs.closeSync(stdin);
      }
      assert.ifError(result.error);
      assert.equal(result.status, 0);
      assert.match(result.stderr, /answer exceeds 10 MiB/);
      assert.equal(result.stdout, "");
    }
    assert.equal(requests.length, count2);
    console.log("Copilot and Antigravity turns, Codex notify, Pi/OpenCode stdin hooks, OpenCode turns, 10 MiB boundary, and oversized-answer checks passed");
  } finally {
    sink.stdin.end();
    await sinkClosed;
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
