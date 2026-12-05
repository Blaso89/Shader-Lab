import { createHash, randomUUID } from "node:crypto";
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

function requiredPath(name) {
  const value = process.env[name];
  if (!value) throw new Error(`${name} is required`);
  return path.resolve(value);
}

function integerEnv(name, fallback, minimum) {
  const raw = process.env[name];
  if (raw === undefined) return fallback;
  if (!/^\d+$/.test(raw)) throw new Error(`${name} must be an integer`);
  const value = Number(raw);
  if (!Number.isSafeInteger(value) || value < minimum) {
    throw new Error(`${name} must be >= ${minimum}`);
  }
  return value;
}

const dumpDir = requiredPath("HELA_DUMP_DIR");
const overridesDir = requiredPath("HELA_OVERRIDES_DIR");
const stagingRoot = requiredPath("HELA_STAGING_ROOT");
const shaderLabModule = requiredPath("HELA_SHADERLAB_MODULE");
const shaderLabDist = path.dirname(shaderLabModule);
const forgeLogPath = process.env.HELA_FORGE_LOG
  ? path.resolve(process.env.HELA_FORGE_LOG)
  : path.join(stagingRoot, "shaderforge.log");
const logPath = process.env.HELA_PROXY_LOG ? path.resolve(process.env.HELA_PROXY_LOG) : undefined;
const bindingMapPath = process.env.HELA_BINDING_MAP
  ? path.resolve(process.env.HELA_BINDING_MAP)
  : undefined;

const maxConcurrent = integerEnv("HELA_FORGE_CONCURRENCY", 2, 1);
const retryLimit = integerEnv("HELA_FORGE_RETRY_LIMIT", 2, 0);
const retryDelayMs = integerEnv("HELA_FORGE_RETRY_DELAY_MS", 3000, 1);

function writeLog(message) {
  const line = `${new Date().toISOString()} [Hela-ShaderForge] ${message}`;
  console.log(line);
  try {
    fs.appendFileSync(forgeLogPath, `${line}\n`, "utf8");
  } catch (error) {
    console.error(`${line} LOG_WRITE_ERROR path=${forgeLogPath} error=${String(error?.message ?? error)}`);
  }
}

function containsPath(parent, candidate) {
  const relative = path.relative(parent, candidate);
  return relative === "" || (!relative.startsWith(`..${path.sep}`) &&
    relative !== ".." && !path.isAbsolute(relative));
}

await fs.promises.mkdir(path.dirname(forgeLogPath), { recursive: true });

if (!fs.existsSync(dumpDir) || !fs.statSync(dumpDir).isDirectory()) {
  writeLog(`FATAL HELA_DUMP_DIR is not an existing directory: ${dumpDir}`);
  throw new Error(`HELA_DUMP_DIR is not an existing directory: ${dumpDir}`);
}
if (containsPath(dumpDir, stagingRoot) || containsPath(stagingRoot, dumpDir) ||
    containsPath(dumpDir, overridesDir) || containsPath(overridesDir, dumpDir) ||
    containsPath(overridesDir, stagingRoot) || containsPath(stagingRoot, overridesDir)) {
  writeLog("FATAL dump, override and staging directories must be separate");
  throw new Error("Dump, override and staging directories must be separate");
}
if (!fs.existsSync(shaderLabModule) || !fs.statSync(shaderLabModule).isFile()) {
  writeLog(`FATAL Shader-Lab module not found: ${shaderLabModule}`);
  throw new Error(`Shader-Lab module not found: ${shaderLabModule}`);
}

await fs.promises.mkdir(overridesDir, { recursive: true });
await fs.promises.mkdir(stagingRoot, { recursive: true });

let shaderLabModules;
try {
  shaderLabModules = await Promise.all([
    import(pathToFileURL(shaderLabModule).href),
    import(pathToFileURL(path.join(shaderLabDist, "hela-log-parser.js")).href),
    import(pathToFileURL(path.join(shaderLabDist, "dxil-precompile.js")).href),
  ]);
} catch (error) {
  writeLog(`FATAL Shader-Lab import failed: ${String(error?.message ?? error)}`);
  throw error;
}
const [{ buildHelaOverrideStage }, { parseHelaProxyLogFile }, { fnv1a64 }] = shaderLabModules;
if (typeof buildHelaOverrideStage !== "function" ||
    typeof parseHelaProxyLogFile !== "function" || typeof fnv1a64 !== "function") {
  writeLog("FATAL Shader-Lab module is missing a required export");
  throw new Error("Shader-Lab module is missing a required export");
}

const stableWaitMs = 100;
const maxStableChecks = 200;
const queued = [];
const queuedHashes = new Set();
const inFlightHashes = new Set();
const retryableHashes = new Set();
const completedHashes = new Set();
const abandonedHashes = new Set();
const retryCounts = new Map();
const retryTimers = new Map();
const stats = { dxilSeen: 0, jitReady: 0, jitFail: 0, jitError: 0 };
let activeWorkers = 0;
let stageSequence = 0;
let cachedLogState = "";
let cachedLogReport;
let logDebounce;

function isShaderFile(name) {
  return /^[0-9a-f]{16}\.dxil$/.test(name);
}

function enqueue(hash, reason) {
  const normalized = hash.toLowerCase();
  if (completedHashes.has(normalized) || abandonedHashes.has(normalized) ||
      queuedHashes.has(normalized) || inFlightHashes.has(normalized)) return;
  const retryTimer = retryTimers.get(normalized);
  if (retryTimer) {
    clearTimeout(retryTimer);
    retryTimers.delete(normalized);
  }
  queuedHashes.add(normalized);
  queued.push({ hash: normalized, reason });
  void drainQueue();
}

async function waitForStableFile(filePath) {
  let previous = "";
  let stableChecks = 0;
  for (let i = 0; i < maxStableChecks; i++) {
    let stat;
    try {
      stat = await fs.promises.lstat(filePath);
    } catch (error) {
      if (error?.code !== "ENOENT") throw error;
      await new Promise((resolve) => setTimeout(resolve, stableWaitMs));
      continue;
    }
    if (!stat.isFile() || stat.isSymbolicLink()) {
      throw new Error(`DXIL dump is not a regular file: ${filePath}`);
    }
    if (stat.size === 0) {
      await new Promise((resolve) => setTimeout(resolve, stableWaitMs));
      continue;
    }
    const current = `${stat.size}:${stat.mtimeMs}`;
    if (current === previous) {
      stableChecks++;
      if (stableChecks >= 2) return;
    } else {
      previous = current;
      stableChecks = 0;
    }
    await new Promise((resolve) => setTimeout(resolve, stableWaitMs));
  }
  throw new Error(`DXIL dump did not stabilize: ${filePath}`);
}

async function getLogReport() {
  if (!logPath) return undefined;
  let stat;
  try {
    stat = await fs.promises.stat(logPath);
  } catch (error) {
    if (error?.code === "ENOENT") return undefined;
    throw error;
  }
  const state = `${stat.size}:${stat.mtimeMs}`;
  if (state !== cachedLogState) {
    cachedLogState = state;
    try {
      cachedLogReport = parseHelaProxyLogFile(logPath);
    } catch (error) {
      cachedLogReport = undefined;
      writeLog(`JIT_LOG_UNAVAILABLE reason=${String(error?.message ?? error)}`);
    }
  }
  return cachedLogReport;
}

async function atomicPromote(sourcePath, destinationPath, expectedSha256) {
  await fs.promises.mkdir(path.dirname(destinationPath), { recursive: true });
  let existing;
  try {
    existing = await fs.promises.readFile(destinationPath);
  } catch (error) {
    if (error?.code !== "ENOENT") throw error;
  }
  if (existing) {
    const existingSha = createHash("sha256").update(existing).digest("hex");
    if (existingSha === expectedSha256.toLowerCase()) return "already-present";
    throw new Error(`refusing to replace different override: ${destinationPath}`);
  }

  const temporaryPath = `${destinationPath}.tmp-${process.pid}-${randomUUID()}`;
  try {
    await fs.promises.copyFile(sourcePath, temporaryPath, fs.constants.COPYFILE_EXCL);
    const bytes = await fs.promises.readFile(temporaryPath);
    const actualSha = createHash("sha256").update(bytes).digest("hex");
    if (actualSha !== expectedSha256.toLowerCase()) {
      throw new Error(`staged override SHA-256 mismatch: ${sourcePath}`);
    }
    await fs.promises.link(temporaryPath, destinationPath);
    return "promoted";
  } catch (error) {
    let existing;
    try {
      existing = await fs.promises.readFile(destinationPath);
    } catch (readError) {
      if (readError?.code !== "ENOENT") throw readError;
    }
    if (existing) {
      const existingSha = createHash("sha256").update(existing).digest("hex");
      if (existingSha === expectedSha256.toLowerCase()) return "already-present";
      throw new Error(`refusing to replace different override: ${destinationPath}`);
    }
    throw error;
  } finally {
    await fs.promises.rm(temporaryPath, { force: true });
  }
}

async function promoteIncludedEntries(report, requestedHash) {
  if (!Array.isArray(report.entries)) {
    throw new Error("Shader Lab report has no entries array");
  }
  const requestedEntry = report.entries.find(
    (entry) => String(entry.hash).toLowerCase() === requestedHash,
  );
  if (!requestedEntry) {
    throw new Error(`Shader Lab report omitted requested hash ${requestedHash}`);
  }

  let requestedIncluded = false;
  for (const entry of report.entries) {
    const normalizedHash = String(entry.hash ?? "").toLowerCase();
    if (!entry.includedInManifest || !entry.csoPath || !entry.csoSha256) {
      writeLog(`JIT_REJECTED hash=${entry.hash} status=${entry.status} reason=${entry.message}`);
      if (/^[0-9a-f]{16}$/.test(normalizedHash) &&
          (entry.status === "pair-incomplete" || entry.status === "compiled-unpaired")) {
        retryableHashes.add(normalizedHash);
      }
      continue;
    }
    if (!/^[0-9a-f]{16}$/.test(normalizedHash)) {
      throw new Error(`Invalid shader hash in stage report: ${entry.hash}`);
    }
    const sourcePath = path.resolve(entry.csoPath);
    const expectedDir = path.resolve(report.overridesDir);
    if (path.dirname(sourcePath) !== expectedDir ||
        path.basename(sourcePath).toLowerCase() !== `${normalizedHash}.cso`) {
      throw new Error(`Unexpected staged override path: ${sourcePath}`);
    }
    const stat = await fs.promises.lstat(sourcePath);
    if (!stat.isFile() || stat.isSymbolicLink()) {
      throw new Error(`Staged override is not a regular file: ${sourcePath}`);
    }
    const result = await atomicPromote(
      sourcePath,
      path.join(overridesDir, `${normalizedHash}.cso`),
      entry.csoSha256,
    );
    writeLog(`JIT_READY hash=${normalizedHash} status=${entry.status} action=${result}`);
    completedHashes.add(normalizedHash);
    retryableHashes.delete(normalizedHash);
    retryCounts.delete(normalizedHash);
    abandonedHashes.delete(normalizedHash);
    if (normalizedHash === requestedHash) requestedIncluded = true;
  }
  if (!requestedIncluded && requestedEntry.status !== "pair-incomplete" &&
      requestedEntry.status !== "compiled-unpaired") {
    writeLog(`JIT_FAIL hash=${requestedHash} status=${requestedEntry.status}`);
  }
  return requestedIncluded;
}

async function processHash(hash, reason) {
  const dumpPath = path.join(dumpDir, `${hash}.dxil`);
  await waitForStableFile(dumpPath);
  const dumpBytes = await fs.promises.readFile(dumpPath);
  const actualHash = fnv1a64(dumpBytes).toLowerCase();
  if (actualHash !== hash) {
    throw new Error(`dump hash mismatch for ${hash}: content hashes to ${actualHash}`);
  }

  const logReport = await getLogReport();
  const hashes = new Set([hash]);
  for (const pairedHash of logReport?.psToVsMap[hash] ?? []) hashes.add(pairedHash);
  for (const pairedHash of logReport?.vsToPsMap[hash] ?? []) hashes.add(pairedHash);

  stageSequence++;
  const stagingDir = path.join(
    stagingRoot,
    `${hash}-${Date.now()}-${process.pid}-${stageSequence}`,
  );
  const report = await buildHelaOverrideStage({
    dumpDir,
    stagingDir,
    logPath: logReport ? logPath : undefined,
    baselineOverridesDir: overridesDir,
    bindingMapPath,
    onlyHashes: [...hashes],
    requirePairValidationForPs: true,
  });
  const requestedIncluded = await promoteIncludedEntries(report, hash);
  writeLog(`JIT_PROCESSED hash=${hash} reason=${reason} entries=${report.entries.length} staging=${stagingDir}`);
  return requestedIncluded;
}

function scheduleRetry(hash, reason, detail) {
  if (completedHashes.has(hash)) return;
  const attempt = (retryCounts.get(hash) ?? 0) + 1;
  if (attempt > retryLimit) {
    abandonedHashes.add(hash);
    writeLog(`JIT_GIVEUP hash=${hash} retries=${attempt - 1} reason=${detail}`);
    return;
  }
  retryCounts.set(hash, attempt);
  const delay = Math.min(retryDelayMs * attempt, 60000);
  writeLog(`JIT_RETRY hash=${hash} attempt=${attempt}/${retryLimit} delayMs=${delay} reason=${detail}`);
  const timer = setTimeout(() => {
    retryTimers.delete(hash);
    enqueue(hash, `retry:${reason}`);
  }, delay);
  retryTimers.set(hash, timer);
}

function drainQueue() {
  while (activeWorkers < maxConcurrent && queued.length) {
    const item = queued.shift();
    queuedHashes.delete(item.hash);
    if (completedHashes.has(item.hash) || abandonedHashes.has(item.hash) ||
        inFlightHashes.has(item.hash)) continue;

    activeWorkers++;
    inFlightHashes.add(item.hash);
    void (async () => {
      stats.dxilSeen++;
      writeLog(`JIT_START hash=${item.hash} reason=${item.reason}`);
      try {
        const ready = await processHash(item.hash, item.reason);
        if (ready) {
          stats.jitReady++;
          retryCounts.delete(item.hash);
          retryableHashes.delete(item.hash);
          abandonedHashes.delete(item.hash);
        } else {
          stats.jitFail++;
          scheduleRetry(item.hash, item.reason, "candidate-not-included");
        }
      } catch (error) {
        stats.jitError++;
        const detail = String(error?.message ?? error);
        writeLog(`JIT_ERROR hash=${item.hash} reason=${detail}`);
        scheduleRetry(item.hash, item.reason, detail);
      } finally {
        inFlightHashes.delete(item.hash);
        activeWorkers--;
        drainQueue();
      }
    })();
  }
}

function retryPendingPairs(reason) {
  for (const hash of retryableHashes) {
    retryCounts.delete(hash);
    abandonedHashes.delete(hash);
    enqueue(hash, reason);
  }
}

function queueDumpFile(name, reason) {
  if (!isShaderFile(name)) return;
  const hash = path.basename(name, ".dxil").toLowerCase();
  enqueue(hash, reason);
  retryPendingPairs("retry-after-new-shader");
}

writeLog(`watching dump=${dumpDir} overrides=${overridesDir} staging=${stagingRoot} ` +
  `concurrency=${maxConcurrent} retryLimit=${retryLimit} log=${forgeLogPath}`);

const dumpWatcher = fs.watch(dumpDir, (_eventType, filename) => {
  if (filename) queueDumpFile(filename.toString(), "dump-change");
});
dumpWatcher.on("error", (error) => writeLog(`WATCH_ERROR dump=${String(error.message)}`));

const statsTimer = setInterval(() => {
  writeLog(`STATS dxilSeen=${stats.dxilSeen} ready=${stats.jitReady} ` +
    `fail=${stats.jitFail} error=${stats.jitError} queued=${queued.length} ` +
    `inFlight=${inFlightHashes.size}`);
}, 15000);
statsTimer.unref();

for (const name of await fs.promises.readdir(dumpDir)) {
  queueDumpFile(name, "initial-scan");
}

let logWatcher;
if (logPath && fs.existsSync(path.dirname(logPath))) {
  logWatcher = fs.watch(path.dirname(logPath), (_eventType, filename) => {
    if (!filename || filename.toString().toLowerCase() !== path.basename(logPath).toLowerCase()) return;
    if (!logDebounce) {
      logDebounce = setTimeout(() => {
        logDebounce = undefined;
        retryPendingPairs("retry-after-log-change");
      }, 1200);
    }
  });
  logWatcher.on("error", (error) => writeLog(`WATCH_ERROR log=${String(error.message)}`));
} else if (logPath) {
  writeLog(`WATCH_ERROR log-directory-not-found=${path.dirname(logPath)}`);
}

function closeWatchers() {
  dumpWatcher.close();
  logWatcher?.close();
  clearTimeout(logDebounce);
  clearInterval(statsTimer);
  for (const timer of retryTimers.values()) clearTimeout(timer);
  retryTimers.clear();
}

process.once("SIGINT", closeWatchers);
process.once("SIGTERM", closeWatchers);
