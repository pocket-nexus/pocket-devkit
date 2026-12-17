// bun vita/tools/vita-usb.ts — build the zero-hook Pocket Vita USB kernel
// driver (pocket-usb.skprx), its weak user syscall stub archive, and the
// matching libusb-1.0 host daemon (pocket-vita-usbd).
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { BUILD, ROOT } from "./paths.ts";

export const VITA_USB_PID = 0x0f01;

const USB_SRC_DIR = join(ROOT, "vita/tools/vita-usb");
const SOURCE_FILES = [
  "CMakeLists.txt",
  "pocket_usb.yml",
  "pocket_usb_wire.h",
  "pocket_usb.c",
  "pocket_usbd.c",
] as const;

async function run(argv: string[], cwd = ROOT, env = process.env): Promise<void> {
  const child = Bun.spawn(argv, { cwd, env, stdout: "inherit", stderr: "inherit" });
  if ((await child.exited) !== 0) throw new Error(`Vita USB build failed: ${argv.join(" ")}`);
}

/** Build the kernel driver, user syscall stub archive, and optional libusb-1.0 host daemon. */
export async function prepareVitaUsb(options: { host?: boolean } = {}) {
  const cache = join(BUILD, "toolchains/vita-usb");
  const build = join(cache, "build");
  mkdirSync(cache, { recursive: true });

  const hash = createHash("sha256");
  for (const name of SOURCE_FILES) {
    hash.update(name);
    hash.update(readFileSync(join(USB_SRC_DIR, name)));
  }
  const fingerprint = hash.digest("hex");
  const stamp = join(cache, "driver.sha256");
  const driver = join(build, "pocket-usb.skprx");
  const stubLib = join(build, "libPocketVitaUsb_stub_weak.a");

  if (!existsSync(stamp) || readFileSync(stamp, "utf8") !== fingerprint || !existsSync(driver) || !existsSync(stubLib)) {
    const sdk = process.env.VITASDK ?? join(process.env.HOME!, "vitasdk");
    rmSync(build, { recursive: true, force: true });
    mkdirSync(build, { recursive: true });
    await run(["cmake", "-S", USB_SRC_DIR, "-B", build], ROOT, { ...process.env, VITASDK: sdk });
    await run(["cmake", "--build", build, "-j4"], ROOT, { ...process.env, VITASDK: sdk });

    // Enforce zero firmware-private SceSysmemForKernel or taiHEN kernel hook imports.
    const imports = Bun.spawnSync([join(sdk, "bin/arm-vita-eabi-readelf"), "-SW", join(build, "pocket_usb")], {
      stdout: "pipe",
      stderr: "pipe",
    });
    if (imports.exitCode !== 0) throw new Error("cannot inspect Vita USB driver imports");
    const sections = imports.stdout.toString();
    if (/\.vitalink\.fstubs\.(SceSysmemForKernel|taihenForKernel)\b/.test(sections)) {
      throw new Error("Vita USB driver imports forbidden kernel-private or hook libraries");
    }
    writeFileSync(stamp, fingerprint);
  }

  const host = join(cache, "pocket-vita-usbd");
  const hostStamp = join(cache, "host.sha256");
  if (options.host && (!existsSync(host) || !existsSync(hostStamp) || readFileSync(hostStamp, "utf8") !== fingerprint)) {
    const pkg = Bun.spawnSync(["pkg-config", "--cflags", "--libs", "libusb-1.0"], { stdout: "pipe", stderr: "pipe" });
    if (pkg.exitCode !== 0) {
      throw new Error("Vita USB host requires libusb-1.0 and pkg-config (macOS: brew install libusb pkgconf)");
    }
    const flags = pkg.stdout.toString().trim().split(/\s+/).filter(Boolean);
    await run([
      process.env.CC ?? "cc",
      "-O2",
      "-Wall",
      "-Wextra",
      `-I${USB_SRC_DIR}`,
      join(USB_SRC_DIR, "pocket_usbd.c"),
      ...flags,
      "-o",
      host,
    ]);
    writeFileSync(hostStamp, fingerprint);
  }

  return { driver, stubDir: build, host, fingerprint };
}

if (import.meta.main) console.log(JSON.stringify(await prepareVitaUsb({ host: true }), null, 2));
