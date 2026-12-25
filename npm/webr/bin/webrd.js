#!/usr/bin/env node
"use strict";

const { spawn } = require("child_process");
const { resolveBinaryPath } = require("../lib/platform.cjs");

let binPath;
try {
  binPath = resolveBinaryPath();
} catch (err) {
  console.error(`[webrd] ${err.message}`);
  process.exit(1);
}

const child = spawn(binPath, process.argv.slice(2), {
  stdio: "inherit",
  windowsHide: false,
});

const forwardSignal = (sig) => {
  if (!child.killed) {
    try {
      child.kill(sig);
    } catch {
      // Child already exited.
    }
  }
};

process.on("SIGINT", () => forwardSignal("SIGINT"));
process.on("SIGTERM", () => forwardSignal("SIGTERM"));

child.on("error", (err) => {
  console.error(`[webrd] Failed to spawn ${binPath}: ${err.message}`);
  process.exit(1);
});

child.on("exit", (code, signal) => {
  if (signal) {
    try {
      process.kill(process.pid, signal);
    } catch {
      process.exit(1);
    }
    return;
  }
  process.exit(code === null ? 1 : code);
});
