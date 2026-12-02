import * as fs from "node:fs";
import * as path from "node:path";
import { fileURLToPath } from "node:url";
import { randomUUID } from "node:crypto";

const STATUS_FILE = path.resolve(
  path.dirname(fileURLToPath(import.meta.url)),
  "..",
  ".mcp-status.json",
);
const TASK_HISTORY_FILE = path.resolve(
  path.dirname(fileURLToPath(import.meta.url)),
  "..",
  ".mcp-task-history.jsonl",
);

export type TaskOutcome = "succeeded" | "failed" | "incomplete";

export interface TaskHistoryEntry {
  id: string;
  tool: string;
  detail?: string;
  startedAt: number;
  endedAt: number;
  durationMs: number;
  processed?: number;
  total?: number;
  percent: number;
  outcome: TaskOutcome;
}

interface ActiveTask {
  id: string;
  tool: string;
  detail?: string;
  startedAt: number;
  processed?: number;
  total?: number;
  currentItem?: string;
  expectedDurationMs?: number;
}

interface StatusFile {
  activeTasks: ActiveTask[];
  history: Record<string, number>;
}

function loadHistory(): Record<string, number> {
  try {
    const parsed = JSON.parse(fs.readFileSync(STATUS_FILE, "utf8"));
    return parsed.history ?? {};
  } catch {
    return {};
  }
}

// Mappa in-memory = unica fonte di verità per i task realmente in corso nel
// processo. Il file su disco è uno specchio best-effort per l'estensione;
// non viene mai riletto per ripristinare activeTasks (un file rimasto da un
// processo terminato in modo anomalo non deve restare "in corso" per sempre).
const tasks = new Map<string, ActiveTask>();
let history: Record<string, number> = loadHistory();

function persist() {
  try {
    const snapshot: StatusFile = {
      activeTasks: Array.from(tasks.values()).sort((a, b) => a.startedAt - b.startedAt),
      history,
    };
    fs.writeFileSync(STATUS_FILE, JSON.stringify(snapshot), "utf8");
  } catch {
    // Best-effort status reporting must not interrupt MCP tool execution.
  }
}

function isCancellation(error: unknown): boolean {
  if (!error || typeof error !== "object") return false;
  const value = error as { name?: unknown; code?: unknown };
  return value.name === "AbortError" ||
    value.name === "CancellationError" ||
    value.name === "CancelledError" ||
    value.code === "ABORT_ERR";
}

function isCancellationResult(result: unknown): boolean {
  if (!result || typeof result !== "object") return false;
  const value = result as { content?: Array<{ text?: unknown }> };
  return Array.isArray(value.content) &&
    value.content.some((item) =>
      typeof item?.text === "string" && /\b(cancelled|canceled|annullato|annullamento)\b/i.test(item.text),
    );
}

export function createTaskHistoryEntry(
  task: ActiveTask,
  result: unknown,
  error: unknown,
  didThrow: boolean,
  endedAt = Date.now(),
): TaskHistoryEntry {
  const total = task.total;
  const processed = task.processed ?? 0;
  const failed = didThrow ||
    Boolean(result && typeof result === "object" && (result as { isError?: unknown }).isError === true);
  const cancelled = isCancellation(error) || isCancellationResult(result);
  const outcome: TaskOutcome = cancelled
    ? "incomplete"
    : failed
      ? "failed"
      : total !== undefined && total > 0 && processed < total
        ? "incomplete"
        : "succeeded";
  const percent = total !== undefined && total > 0
    ? Math.max(0, Math.min(100, Math.round((processed / total) * 100)))
    : outcome === "succeeded" ? 100 : 0;

  return {
    id: task.id,
    tool: task.tool,
    detail: task.detail,
    startedAt: task.startedAt,
    endedAt,
    durationMs: Math.max(0, endedAt - task.startedAt),
    processed: task.processed,
    total,
    percent,
    outcome,
  };
}

function appendTaskHistory(entry: TaskHistoryEntry) {
  try {
    fs.appendFileSync(TASK_HISTORY_FILE, `${JSON.stringify(entry)}\n`, { encoding: "utf8", flag: "a" });
  } catch (error) {
    const detail = error instanceof Error ? error.message : String(error);
    console.error(`[mcp-status] impossibile salvare lo storico MCP: ${detail}`);
  }
}

export function startTask(tool: string, detail?: string): string {
  const id = randomUUID();
  tasks.set(id, {
    id,
    tool,
    detail,
    startedAt: Date.now(),
    expectedDurationMs: history[tool],
  });
  persist();
  return id;
}

export function tickTask(
  id: string,
  update: { processed: number; total: number; currentItem?: string },
) {
  const task = tasks.get(id);
  if (!task) return;
  Object.assign(task, update);
  persist();
}

export function endTask(id: string, result?: unknown, error?: unknown, didThrow = false) {
  const task = tasks.get(id);
  if (task) {
    const duration = Date.now() - task.startedAt;
    const prev = history[task.tool];
    history[task.tool] = prev === undefined ? duration : prev * 0.7 + duration * 0.3;
    appendTaskHistory(createTaskHistoryEntry(task, result, error, didThrow));
  }
  tasks.delete(id);
  persist();
}

/**
 * Esegue fn immediatamente, senza attendere altri task: la concorrenza reale
 * tra tool MCP non viene più serializzata. `fn` riceve un `report(update)`
 * da chiamare nei cicli multi-elemento al posto del vecchio `tickTask()` globale,
 * così ogni chiamata aggiorna SOLO il proprio task nella mappa.
 */
export async function withTaskTracking<T>(
  tool: string,
  detail: string | undefined,
  fn: (report: (update: { processed: number; total: number; currentItem?: string }) => void) => Promise<T>,
): Promise<T> {
  const id = startTask(tool, detail);
  try {
    const result = await fn((update) => tickTask(id, update));
    endTask(id, result);
    return result;
  } catch (error) {
    endTask(id, undefined, error, true);
    throw error;
  }
}
