import fs from "node:fs";
import path from "node:path";
import { execFile } from "node:child_process";
import { promisify } from "node:util";

const execFileAsync = promisify(execFile);
const BAMBU_CONNECT_APP_PATH = "/Applications/Bambu Connect.app";
const BAMBU_CONNECT_SCHEME = "bambu-connect://import-file";

export type BambuConnectImportOptions = {
  filePath: string;
  name?: string;
  version?: string;
};

function resolveImportFilePath(rawPath: string): string {
  const trimmed = rawPath.trim();
  if (!trimmed) {
    throw new Error("file_path is required.");
  }

  const filePath = path.resolve(trimmed);
  if (!/\.(?:gcode|3mf)$/i.test(filePath)) {
    throw new Error("Bambu Connect import accepts a .gcode or .3mf file.");
  }

  let stat: fs.Stats;
  try {
    stat = fs.statSync(filePath);
    fs.accessSync(filePath, fs.constants.R_OK);
  } catch {
    throw new Error(`Bambu Connect import file is not readable: ${filePath}`);
  }

  if (!stat.isFile()) {
    throw new Error(`Bambu Connect import path is not a regular file: ${filePath}`);
  }

  return filePath;
}

function defaultImportName(filePath: string): string {
  const name = path.basename(filePath)
    .replace(/\.gcode\.3mf$/i, "")
    .replace(/\.3mf$/i, "")
    .replace(/\.gcode$/i, "")
    .trim();
  return name || "Bambu print";
}

export function buildBambuConnectImportUrl(options: BambuConnectImportOptions): string {
  const filePath = resolveImportFilePath(options.filePath);
  const name = options.name?.trim() || defaultImportName(filePath);
  const version = options.version?.trim() || "1.0.0";
  if (!version) {
    throw new Error("version must not be empty.");
  }

  const url = new URL(BAMBU_CONNECT_SCHEME);
  url.searchParams.set("path", filePath);
  url.searchParams.set("name", name);
  url.searchParams.set("version", version);
  return url.toString();
}

/**
 * Windows: Bambu Connect's installer registers the bambu-connect:// link.
 * Returns the program that link opens, or undefined when it is not registered.
 */
async function windowsBambuConnectApp(): Promise<string | undefined> {
  for (const root of ["HKCU", "HKLM"]) {
    try {
      const { stdout } = await execFileAsync(
        "reg.exe", ["query", `${root}\\Software\\Classes\\bambu-connect\\shell\\open\\command`, "/ve"],
        { encoding: "utf8", timeout: 10_000, windowsHide: true }
      );
      const command = /REG_(?:EXPAND_)?SZ\s+(.+)/.exec(String(stdout))?.[1]?.trim();
      if (!command) continue;
      return /^"([^"]+)"/.exec(command)?.[1] ?? command.split(/\s+/)[0];
    } catch { /* not registered under this root */ }
  }
  return undefined;
}

export async function importFileViaBambuConnect(
  options: BambuConnectImportOptions
): Promise<Record<string, unknown>> {
  if (process.platform !== "darwin" && process.platform !== "win32") {
    throw new Error("Bambu Connect URL handoff is supported on macOS and Windows.");
  }
  const appPath = process.platform === "win32" ? await windowsBambuConnectApp() : BAMBU_CONNECT_APP_PATH;
  if (!appPath || !fs.existsSync(appPath)) {
    throw new Error(process.platform === "win32"
      ? "Bambu Connect is not installed: its bambu-connect:// link is not registered. Install Bambu Connect from Bambu Lab and sign in once."
      : `Bambu Connect is not installed at ${BAMBU_CONNECT_APP_PATH}.`);
  }

  const filePath = resolveImportFilePath(options.filePath);
  const name = options.name?.trim() || defaultImportName(filePath);
  const version = options.version?.trim() || "1.0.0";
  const url = buildBambuConnectImportUrl({ filePath, name, version });
  // Windows: hand the link to the shell without cmd.exe, which would split it at "&".
  const { stdout, stderr } = process.platform === "win32"
    ? await execFileAsync("rundll32.exe", ["url.dll,FileProtocolHandler", url], { encoding: "utf8", timeout: 30_000, windowsHide: true })
    : await execFileAsync("/usr/bin/open", ["-a", BAMBU_CONNECT_APP_PATH, url], { encoding: "utf8", timeout: 30_000 });

  return {
    status: "handoff_ready",
    app: "Bambu Connect",
    app_path: appPath,
    route: BAMBU_CONNECT_SCHEME,
    file_path: filePath,
    project_name: name,
    version,
    opened: true,
    url,
    stdout: String(stdout || "").trim() || undefined,
    stderr: String(stderr || "").trim() || undefined,
    note: "The file was handed to Bambu Connect. Review the selected printer and plate there, then start printing from Bambu Connect when ready; this handoff does not start a print by itself.",
  };
}
