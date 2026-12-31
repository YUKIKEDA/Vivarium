import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { VivariumContract, exportPythonSdk } from "../dist/index.js";

// Verify non-finite offsets (NaN) are rejected before calling koffi.encode.
const contract = new VivariumContract("ts_smoke");
const host = contract.createHost();
try {
  const blob = host.allocBlob(8);
  try {
    assert.throws(() => blob.writeBytes(new Uint8Array([1]), Number.NaN), RangeError);
  } finally {
    blob.close();
  }
} finally {
  await host.dispose();
}

// Verify exportPythonSdk emits a complete Python guest package from normalized SchemaIr JSON.
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "viv-ts-sdk-"));
try {
  const ir = JSON.stringify({
    schemaVersion: "0.1",
    packageName: "ts_sdk_smoke",
    envPrefix: "TS_SDK_SMOKE",
    appFolder: "TsSdkSmoke",
    enums: [],
    structs: [],
    unions: [],
    methods: [],
    events: [],
  });
  exportPythonSdk(ir, dir);
  assert.ok(fs.existsSync(path.join(dir, "ts_sdk_smoke", "__init__.py")));
} finally {
  fs.rmSync(dir, { recursive: true, force: true });
}

console.log("TS_SMOKE_OK");
