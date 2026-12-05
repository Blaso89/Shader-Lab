import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import test from "node:test";

function fnv1a64(bytes) {
  let hash = 0xcbf29ce484222325n;
  for (const byte of bytes) {
    hash = BigInt.asUintN(64, (hash ^ BigInt(byte)) * 0x100000001b3n);
  }
  return hash.toString(16).padStart(16, "0");
}

test("promotes validated candidates with bounded concurrency, retries and persistent logs", { timeout: 20000 }, async () => {
  const root = await fs.promises.mkdtemp(path.join(os.tmpdir(), "hela-shaderforge-test-"));
  let watcher;
  try {
    const dist = path.join(root, "dist");
    const dumpDir = path.join(root, "dump");
    const overridesDir = path.join(root, "overrides");
    const stagingRoot = path.join(root, "staging");
    const logPath = path.join(root, "shaderforge.log");
    const maxActivePath = path.join(root, "max-active.txt");
    await fs.promises.mkdir(dist, { recursive: true });
    await fs.promises.mkdir(dumpDir, { recursive: true });
    await fs.promises.writeFile(path.join(dist, "package.json"), '{"type":"module"}');
    await fs.promises.writeFile(
      path.join(dist, "hela-log-parser.js"),
      "export function parseHelaProxyLogFile() { return { psToVsMap: {}, vsToPsMap: {} }; }\n",
    );
    await fs.promises.writeFile(
      path.join(dist, "dxil-precompile.js"),
      `export function fnv1a64(bytes) {
        let hash = 0xcbf29ce484222325n;
        for (const byte of bytes) hash = BigInt.asUintN(64, (hash ^ BigInt(byte)) * 0x100000001b3n);
        return hash.toString(16).padStart(16, "0");
      }\n`,
    );

    const includedBytes = Buffer.from("included-dxil");
    const excludedBytes = Buffer.from("excluded-dxil");
    const includedHash = fnv1a64(includedBytes);
    const excludedHash = fnv1a64(excludedBytes);
    await fs.promises.writeFile(path.join(dumpDir, `${includedHash}.dxil`), includedBytes);
    await fs.promises.writeFile(path.join(dumpDir, `${excludedHash}.dxil`), excludedBytes);

    await fs.promises.writeFile(
      path.join(dist, "hela-pipeline.js"),
      `import fs from "node:fs/promises";
      import path from "node:path";
      import { createHash } from "node:crypto";
      let active = 0;
      let maximumActive = 0;
      export async function buildHelaOverrideStage(options) {
        active++;
        maximumActive = Math.max(maximumActive, active);
        try {
          await new Promise((resolve) => setTimeout(resolve, 150));
          const hash = options.onlyHashes[0];
          const overridesDir = path.join(options.stagingDir, "overrides");
          await fs.mkdir(overridesDir, { recursive: true });
          if (hash === "${excludedHash}") {
            return { overridesDir, entries: [{
              hash, status: "blocked", includedInManifest: false,
              message: "intentionally excluded by test",
            }] };
          }
          const csoPath = path.join(overridesDir, hash + ".cso");
          const bytes = Buffer.from("validated-sm5-cso");
          await fs.writeFile(csoPath, bytes);
          return { overridesDir, entries: [{
            hash, status: "compiled-candidate", includedInManifest: true, csoPath,
            csoSha256: createHash("sha256").update(bytes).digest("hex"),
            message: "test candidate",
          }] };
        } finally {
          await fs.writeFile(process.env.HELA_TEST_MAX_ACTIVE, String(maximumActive));
          active--;
        }
      }\n`,
    );

    const env = {
      ...process.env,
      HELA_DUMP_DIR: dumpDir,
      HELA_OVERRIDES_DIR: overridesDir,
      HELA_STAGING_ROOT: stagingRoot,
      HELA_SHADERLAB_MODULE: path.join(dist, "hela-pipeline.js"),
      HELA_FORGE_CONCURRENCY: "2",
      HELA_FORGE_RETRY_LIMIT: "1",
      HELA_FORGE_RETRY_DELAY_MS: "25",
      HELA_FORGE_LOG: logPath,
      HELA_TEST_MAX_ACTIVE: maxActivePath,
    };
    const watcherPath = fileURLToPath(new URL("./watch.mjs", import.meta.url));
    watcher = spawn(process.execPath, [watcherPath], { env, stdio: ["ignore", "pipe", "pipe"] });
    let output = "";
    watcher.stdout.on("data", (chunk) => { output += chunk.toString(); });
    watcher.stderr.on("data", (chunk) => { output += chunk.toString(); });

    const deadline = Date.now() + 15000;
    while (Date.now() < deadline &&
        (!output.includes(`JIT_READY hash=${includedHash}`) ||
         !output.includes(`JIT_GIVEUP hash=${excludedHash}`))) {
      if (watcher.exitCode !== null) break;
      await new Promise((resolve) => setTimeout(resolve, 100));
    }

    assert.ok(output.includes(`JIT_READY hash=${includedHash}`), output);
    assert.ok(output.includes(`JIT_REJECTED hash=${excludedHash} status=blocked`), output);
    assert.ok(output.includes(`JIT_RETRY hash=${excludedHash} attempt=1/1`), output);
    assert.ok(output.includes(`JIT_GIVEUP hash=${excludedHash} retries=1`), output);
    assert.equal(await fs.promises.readFile(maxActivePath, "utf8"), "2");
    const persistedLog = await fs.promises.readFile(logPath, "utf8");
    assert.ok(persistedLog.includes(`JIT_READY hash=${includedHash}`), persistedLog);
    assert.ok(persistedLog.includes(`JIT_GIVEUP hash=${excludedHash}`), persistedLog);
    assert.equal(
      await fs.promises.readFile(path.join(overridesDir, `${includedHash}.cso`), "utf8"),
      "validated-sm5-cso",
    );
    await assert.rejects(fs.promises.access(path.join(overridesDir, `${excludedHash}.cso`)));
  } finally {
    if (watcher && watcher.exitCode === null) {
      const closed = new Promise((resolve) => watcher.once("close", resolve));
      watcher.kill("SIGTERM");
      await closed;
    }
    await fs.promises.rm(root, { recursive: true, force: true });
  }
});
