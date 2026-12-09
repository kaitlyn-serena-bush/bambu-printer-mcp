import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { servePrintFile } from "../dist/printers/http-serve.js";

test("servePrintFile serves the file once to the printer's address on a one-time path", async () => {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "http-serve-"));
  const file = path.join(dir, "job.3mf");
  await fs.writeFile(file, "print-bytes");
  const served = await servePrintFile(file, "127.0.0.1", "job.gcode.3mf");
  try {
    assert.match(served.url, /^http:\/\/127\.0\.0\.1:\d+\/[0-9a-f]{32}\/job\.gcode\.3mf$/);
    const wrong = await fetch(served.url.replace(/\/[0-9a-f]{32}\//, "/00000000000000000000000000000000/"));
    assert.equal(wrong.status, 404);
    await wrong.arrayBuffer();
    assert.equal(await served.fetched(50), false);
    const head = await fetch(served.url, { method: "HEAD" });
    assert.equal(head.headers.get("content-length"), "11");
    const body = await (await fetch(served.url)).text();
    assert.equal(body, "print-bytes");
    assert.equal(await served.fetched(2000), true);
  } finally {
    await served.close();
    await fs.rm(dir, { recursive: true, force: true }).catch(() => {});
  }
});

test("servePrintFile answers 404 to any address other than the printer's", async () => {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "http-serve-"));
  const file = path.join(dir, "job.3mf");
  await fs.writeFile(file, "print-bytes");
  // 127.0.0.2 routes over loopback, so the listener binds 127.0.0.1 and our request comes from 127.0.0.1.
  const served = await servePrintFile(file, "127.0.0.2", "job.3mf");
  try {
    const response = await fetch(served.url);
    assert.equal(response.status, 404);
    await response.arrayBuffer();
  } finally {
    await served.close();
    await fs.rm(dir, { recursive: true, force: true }).catch(() => {});
  }
});
