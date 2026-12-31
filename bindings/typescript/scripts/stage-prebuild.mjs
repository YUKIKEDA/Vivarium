/**
 * Stages the host platform's built `vivarium_ffi` shared library into
 * `prebuilds/<platform>-<arch>/` so `npm pack` produces a self-contained tarball.
 */

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

/**
 * Returns the OS-specific shared library filename for `vivarium_ffi`.
 *
 * @returns Shared library basename for the active Node.js platform.
 */
function libFileName() {
  if (process.platform === "win32") return "vivarium_ffi.dll";
  if (process.platform === "darwin") return "libvivarium_ffi.dylib";
  return "libvivarium_ffi.so";
}

/**
 * Locates the built `vivarium_ffi` library from env override or Cargo target folders.
 *
 * @param pkgRoot - Absolute path to `bindings/typescript`.
 * @param fileName - Platform-specific shared library filename.
 * @returns Absolute path to the first existing shared library, or `null` when absent.
 */
function locateLibrary(pkgRoot, fileName) {
  const candidates = [];
  if (process.env.VIVARIUM_FFI_LIB) {
    candidates.push(process.env.VIVARIUM_FFI_LIB);
  }
  if (process.env.VIVARIUM_FFI_LIB_DIR) {
    candidates.push(path.join(process.env.VIVARIUM_FFI_LIB_DIR, fileName));
  }
  const repoRoot = path.resolve(pkgRoot, "..", "..");
  candidates.push(path.join(repoRoot, "target", "release", fileName));
  candidates.push(path.join(repoRoot, "target", "debug", fileName));

  for (const cand of candidates) {
    if (fs.existsSync(cand)) {
      return cand;
    }
  }
  return null;
}

/**
 * Copies the located native library into `prebuilds/<platform>-<arch>/<fileName>`.
 */
function main() {
  const ifPresent = process.argv.includes("--if-present");
  const scriptDir = path.dirname(fileURLToPath(import.meta.url));
  const pkgRoot = path.resolve(scriptDir, "..");
  const fileName = libFileName();
  const src = locateLibrary(pkgRoot, fileName);

  if (!src) {
    if (ifPresent) {
      console.log(`stage-prebuild: ${fileName} not found; skipping (--if-present).`);
      return;
    }
    console.error(`stage-prebuild: could not find ${fileName}. Build vivarium-ffi or set VIVARIUM_FFI_LIB.`);
    process.exit(1);
  }

  const destDir = path.join(pkgRoot, "prebuilds", `${process.platform}-${process.arch}`);
  fs.mkdirSync(destDir, { recursive: true });
  const dest = path.join(destDir, fileName);
  fs.copyFileSync(src, dest);
  console.log(`stage-prebuild: staged ${src} -> ${dest}`);
}

main();
