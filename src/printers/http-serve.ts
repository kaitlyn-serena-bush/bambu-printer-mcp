// Serves one print file to one printer over plain HTTP on the local network,
// so the printer downloads the job itself (as it does for a cloud print)
// instead of receiving it over FTPS onto an SD card. Verified on an X1C
// (firmware 01.12.00.00, LAN Only + Developer Mode, no SD card) on 2026-12-08:
// the printer sends HEAD, then GET, and prints from its internal cache.
import http from "node:http";
import dgram from "node:dgram";
import { randomBytes } from "node:crypto";
import { createReadStream } from "node:fs";
import fs from "node:fs/promises";

export interface ServedPrintFile {
  /** Address to put in the project_file command's url field. */
  url: string;
  /** Resolves true once the printer has downloaded the whole file, false on timeout. */
  fetched(timeoutMs: number): Promise<boolean>;
  close(): Promise<void>;
}

/** The address of this computer on the network that reaches the printer. */
export function localAddressFacing(printerHost: string): Promise<string> {
  return new Promise((resolve, reject) => {
    const socket = dgram.createSocket("udp4");
    socket.once("error", error => { socket.close(); reject(error); });
    // connect() on UDP sends nothing; it only asks the OS which interface routes there.
    socket.connect(9, printerHost, () => {
      const { address } = socket.address();
      socket.close();
      resolve(address);
    });
  });
}

const sameHost = (remote: string | undefined, printerHost: string): boolean =>
  (remote ?? "").replace(/^::ffff:/, "") === printerHost;

export async function servePrintFile(filePath: string, printerHost: string, fileName: string): Promise<ServedPrintFile> {
  const { size } = await fs.stat(filePath);
  const address = await localAddressFacing(printerHost);
  // An unguessable path, and only the printer's own address is answered.
  const requestPath = `/${randomBytes(16).toString("hex")}/${encodeURIComponent(fileName)}`;
  let markFetched: () => void = () => {};
  const whenFetched = new Promise<void>(resolve => { markFetched = resolve; });

  const server = http.createServer((request, response) => {
    if (!sameHost(request.socket.remoteAddress, printerHost) || request.url !== requestPath ||
        (request.method !== "GET" && request.method !== "HEAD")) {
      response.writeHead(404).end();
      return;
    }
    response.writeHead(200, { "Content-Type": "application/octet-stream", "Content-Length": size });
    if (request.method === "HEAD") { response.end(); return; }
    const stream = createReadStream(filePath);
    stream.on("error", () => response.destroy());
    response.on("finish", markFetched);
    stream.pipe(response);
  });
  await new Promise<void>((resolve, reject) => {
    server.once("error", reject);
    server.listen(0, address, () => resolve());
  });
  const { port } = server.address() as { port: number };

  return {
    url: `http://${address}:${port}${requestPath}`,
    fetched: timeoutMs => Promise.race([
      whenFetched.then(() => true),
      new Promise<boolean>(resolve => { const timer = setTimeout(() => resolve(false), timeoutMs); timer.unref?.(); }),
    ]),
    close: () => new Promise<void>(resolve => { server.closeAllConnections?.(); server.close(() => resolve()); }),
  };
}
