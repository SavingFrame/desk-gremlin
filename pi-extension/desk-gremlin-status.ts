import type {
  ExtensionAPI,
  ExtensionContext,
} from "@earendil-works/pi-coding-agent";
import { mkdir, rename, writeFile } from "node:fs/promises";
import { homedir } from "node:os";
import { basename, join } from "node:path";

const HEARTBEAT_MS = 10_000;
const statusDirectory = join(
  process.env.XDG_CACHE_HOME || join(homedir(), ".cache"),
  "pi-agent-status",
);

type AgentState = "idle" | "thinking" | "working" | "waiting" | "stopped";

export default function deskGremlinStatus(pi: ExtensionAPI) {
  let running = false;
  let activeSince: number | null = null;
  let statusFile = "";
  let heartbeat: ReturnType<typeof setInterval> | undefined;
  let writeQueue = Promise.resolve();
  const activeTools = new Map<string, string>();

  function state(): AgentState {
    if (!running) return "idle";
    if ([...activeTools.values()].includes("ask_user_question")) return "waiting";
    if (activeTools.size > 0) return "working";
    return "thinking";
  }

  function save(ctx: ExtensionContext, override?: AgentState) {
    if (!statusFile) return;

    const tools = [...new Set(activeTools.values())];
    const snapshot = {
      sessionId: ctx.sessionManager.getSessionId(),
      pid: process.pid,
      name: pi.getSessionName() || basename(ctx.cwd),
      cwd: ctx.cwd,
      state: override || state(),
      tools,
      model: ctx.model ? `${ctx.model.provider}/${ctx.model.id}` : "",
      reasoning: ctx.thinkingLevel,
      activeSince,
      updatedAt: Date.now(),
    };

    writeQueue = writeQueue
      .then(async () => {
        await mkdir(statusDirectory, { recursive: true });
        const temporary = `${statusFile}.${process.pid}.tmp`;
        await writeFile(temporary, `${JSON.stringify(snapshot)}\n`, "utf8");
        await rename(temporary, statusFile);
      })
      .catch((error) => console.error("desk-gremlin-status:", error));
  }

  pi.on("session_start", async (_event, ctx) => {
    statusFile = join(statusDirectory, `${ctx.sessionManager.getSessionId()}.json`);
    running = false;
    activeSince = null;
    activeTools.clear();
    save(ctx);
    heartbeat = setInterval(() => save(ctx), HEARTBEAT_MS);
  });

  pi.on("session_info_changed", async (_event, ctx) => save(ctx));
  pi.on("model_select", async (_event, ctx) => save(ctx));
  pi.on("thinking_level_select", async (_event, ctx) => save(ctx));

  pi.on("agent_start", async (_event, ctx) => {
    if (!running) activeSince = Date.now();
    running = true;
    save(ctx);
  });

  pi.on("tool_execution_start", async (event, ctx) => {
    activeTools.set(event.toolCallId, event.toolName);
    save(ctx);
  });

  pi.on("tool_execution_end", async (event, ctx) => {
    activeTools.delete(event.toolCallId);
    save(ctx);
  });

  pi.on("agent_settled", async (_event, ctx) => {
    running = false;
    activeSince = null;
    activeTools.clear();
    save(ctx);
  });

  pi.on("session_shutdown", async (_event, ctx) => {
    if (heartbeat) clearInterval(heartbeat);
    heartbeat = undefined;
    running = false;
    activeSince = null;
    activeTools.clear();
    save(ctx, "stopped");
    await writeQueue;
  });
}
