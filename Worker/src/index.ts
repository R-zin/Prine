import { DurableObject } from "cloudflare:workers";

export interface Env {
  PRINT_BUCKET: R2Bucket;
  PRINTER_HUB: DurableObjectNamespace<PrinterHub>;

  // Secrets (configure via `npx wrangler secret put <NAME>`)
  ESP32_DEVICE_SECRET: string;
  API_PRINT_TOKEN: string;
  TELEGRAM_BOT_TOKEN: string;
  TELEGRAM_WEBHOOK_SECRET: string;
  ALLOWED_TELEGRAM_IDS?: string; // Comma-separated chat/user IDs, e.g. "123456789"
  ALLOW_RAW_PDF?: string;
}

type JobStatus = "queued" | "dispatched" | "done" | "failed";

interface JobRow {
  id: string;
  r2_key: string;
  token: string;
  mime: string;
  bytes: number;
  chat_id: string | null;
  status: JobStatus;
  attempts: number;
  error: string | null;
  created_at: number;
  updated_at: number;
  [key: string]: SqlStorageValue;
}

interface TelegramUpdate {
  message?: TelegramMessage;
  edited_message?: TelegramMessage;
}

interface TelegramMessage {
  chat: { id: number };
  from?: { id: number };
  text?: string;
  photo?: Array<{ file_id: string; file_size?: number }>;
  document?: { file_id: string; mime_type?: string; file_name?: string; file_size?: number };
}

const MAX_JOB_BYTES = 10 * 1024 * 1024; // 10 MB cap
const MAX_ATTEMPTS = 3;
const HUB_ID_NAME = "hp-415-primary";

const BASE_ALLOWED_MIMES = new Set([
  "image/jpeg",
  "image/pwg-raster",
  "image/urf",
  "application/PCLm",
]);

function safeEqual(a: string, b: string): boolean {
  const enc = new TextEncoder();
  const bufA = enc.encode(a);
  const bufB = enc.encode(b);
  return bufA.byteLength === bufB.byteLength
    ? crypto.subtle.timingSafeEqual(bufA, bufB)
    : !crypto.subtle.timingSafeEqual(bufA, bufA);
}

function verifyBearer(request: Request, expectedSecret: string): boolean {
  const auth = request.headers.get("Authorization") ?? "";
  if (!auth.startsWith("Bearer ")) return false;
  return safeEqual(auth.slice(7), expectedSecret);
}

function getAllowedMimes(env: Env): Set<string> {
  const mimes = new Set(BASE_ALLOWED_MIMES);
  if (env.ALLOW_RAW_PDF === "true") {
    mimes.add("application/pdf");
  }
  return mimes;
}

function getHubStub(env: Env): DurableObjectStub<PrinterHub> {
  return env.PRINTER_HUB.get(env.PRINTER_HUB.idFromName(HUB_ID_NAME));
}

async function sendTelegramMessage(env: Env, chatId: string, text: string): Promise<void> {
  if (!env.TELEGRAM_BOT_TOKEN || !chatId) return;
  try {
    await fetch(`https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}/sendMessage`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ chat_id: chatId, text }),
    });
  } catch (err) {
    console.error("Telegram sendMessage failed:", err);
  }
}

async function storeAndQueueJob(
  env: Env,
  input: {
    body: ReadableStream<Uint8Array> | ArrayBuffer;
    mime: string;
    chatId: string | null;
  }
): Promise<{ jobId: string; printerOnline: boolean; queueDepth: number }> {
  const jobId = crypto.randomUUID().replace(/-/g, "").slice(0, 12);
  const token = crypto.randomUUID().replace(/-/g, "");
  const r2Key = `jobs/${jobId}.bin`;

  const stored = await env.PRINT_BUCKET.put(r2Key, input.body, {
    httpMetadata: { contentType: input.mime },
    customMetadata: { jobId, mime: input.mime },
  });

  if (!stored || stored.size === 0 || stored.size > MAX_JOB_BYTES) {
    await env.PRINT_BUCKET.delete(r2Key);
    throw new Error(`Invalid job size (${stored?.size ?? 0} bytes)`);
  }

  const stub = getHubStub(env);
  const res = await stub.enqueueJob({
    id: jobId,
    r2Key,
    token,
    mime: input.mime,
    bytes: stored.size,
    chatId: input.chatId,
  });

  return { jobId, ...res };
}

async function handleTelegramWebhook(request: Request, env: Env): Promise<Response> {
  const secret = request.headers.get("X-Telegram-Bot-Api-Secret-Token") ?? "";
  if (!safeEqual(secret, env.TELEGRAM_WEBHOOK_SECRET)) {
    return new Response("Unauthorized", { status: 401 });
  }

  const update = (await request.json()) as TelegramUpdate;
  const msg = update.message ?? update.edited_message;
  if (!msg) return new Response("ok");

  const chatId = String(msg.chat.id);
  const fromId = String(msg.from?.id ?? "");

  if (env.ALLOWED_TELEGRAM_IDS) {
    const allowed = new Set(
      env.ALLOWED_TELEGRAM_IDS.split(",").map((s) => s.trim()).filter(Boolean)
    );
    if (!allowed.has(chatId) && !allowed.has(fromId)) {
      await sendTelegramMessage(env, chatId, "Unauthorized user.");
      return new Response("ok");
    }
  }

  if (msg.text) {
    const cmd = msg.text.trim();
    if (cmd === "/status" || cmd === "/start") {
      const status = await getHubStub(env).getStatus();
      await sendTelegramMessage(
        env,
        chatId,
        `HP Ink Tank 415 Relay\nESP32 Online: ${status.online ? "Yes" : "No"}\nQueued jobs: ${status.queued}\nIn-flight jobs: ${status.dispatched}`
      );
      return new Response("ok");
    }
    await sendTelegramMessage(
      env,
      chatId,
      "Send a photo (JPEG) or a printer-ready file (JPEG / PWG-Raster / PCLm). Use /status to check relay state."
    );
    return new Response("ok");
  }

  let fileId: string | null = null;
  let mime = "";
  let declaredSize = 0;

  if (msg.photo && msg.photo.length > 0) {
    const best = msg.photo[msg.photo.length - 1];
    fileId = best.file_id;
    mime = "image/jpeg";
    declaredSize = best.file_size ?? 0;
  } else if (msg.document) {
    fileId = msg.document.file_id;
    mime = msg.document.mime_type ?? "";
    declaredSize = msg.document.file_size ?? 0;
  }

  if (!fileId) {
    return new Response("ok");
  }

  if (!getAllowedMimes(env).has(mime)) {
    await sendTelegramMessage(
      env,
      chatId,
      `Unsupported MIME type "${mime || "unknown"}". HP 415 requires JPEG, PWG-Raster, or PCLm.`
    );
    return new Response("ok");
  }

  if (declaredSize > MAX_JOB_BYTES) {
    await sendTelegramMessage(env, chatId, "File exceeds 10 MB limit.");
    return new Response("ok");
  }

  const metaRes = await fetch(
    `https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}/getFile?file_id=${encodeURIComponent(fileId)}`
  );
  const metaJson = (await metaRes.json()) as { ok: boolean; result?: { file_path?: string } };
  const filePath = metaJson.result?.file_path;
  if (!metaJson.ok || !filePath) {
    await sendTelegramMessage(env, chatId, "Failed to retrieve file metadata from Telegram.");
    return new Response("ok");
  }

  const fileRes = await fetch(`https://api.telegram.org/file/bot${env.TELEGRAM_BOT_TOKEN}/${filePath}`);
  if (!fileRes.ok || !fileRes.body) {
    await sendTelegramMessage(env, chatId, "Failed to download file from Telegram.");
    return new Response("ok");
  }

  // R2Bucket.put() requires known length on ReadableStreams; fall back to ArrayBuffer if Content-Length is absent
  const payload = fileRes.headers.get("content-length")
    ? fileRes.body
    : await fileRes.arrayBuffer();

  try {
    const queued = await storeAndQueueJob(env, { body: payload, mime, chatId });
    await sendTelegramMessage(
      env,
      chatId,
      `Queued job #${queued.jobId} (${mime}). ESP32 ${queued.printerOnline ? "is printing now" : "is offline; will print when online"}.`
    );
  } catch (err) {
    await sendTelegramMessage(env, chatId, `Queue failed: ${(err as Error).message}`);
  }

  return new Response("ok");
}

async function handleApiPrint(request: Request, env: Env): Promise<Response> {
  if (!verifyBearer(request, env.API_PRINT_TOKEN)) {
    return new Response("Unauthorized", { status: 401 });
  }

  const mime = (request.headers.get("Content-Type") ?? "").split(";")[0].trim();
  if (!getAllowedMimes(env).has(mime)) {
    return Response.json(
      { error: "unsupported_mime", allowed: [...getAllowedMimes(env)] },
      { status: 415 }
    );
  }

  const lenHeader = request.headers.get("Content-Length");
  if (lenHeader && Number(lenHeader) > MAX_JOB_BYTES) {
    return new Response("Payload too large", { status: 413 });
  }

  const body = lenHeader && request.body ? request.body : await request.arrayBuffer();
  const result = await storeAndQueueJob(env, { body, mime, chatId: null });
  return Response.json({ ok: true, ...result }, { status: 202 });
}

function parseSingleByteRange(
  rangeHeader: string,
  totalBytes: number
): { offset: number; length: number; end: number } | null {
  const m = /^bytes=(\d+)-(\d*)$/i.exec(rangeHeader.trim());
  if (!m) return null;
  const offset = Number(m[1]);
  const end = m[2] ? Math.min(Number(m[2]), totalBytes - 1) : totalBytes - 1;
  if (!Number.isFinite(offset) || !Number.isFinite(end) || offset < 0 || offset > end || offset >= totalBytes) {
    return null;
  }
  return { offset, end, length: end - offset + 1 };
}

async function handleJobDownload(request: Request, env: Env, jobId: string): Promise<Response> {
  if (!verifyBearer(request, env.ESP32_DEVICE_SECRET)) {
    return new Response("Unauthorized", { status: 401 });
  }

  const url = new URL(request.url);
  const jobToken = request.headers.get("X-Job-Token") ?? url.searchParams.get("token") ?? "";
  const job = await getHubStub(env).verifyJobToken(jobId, jobToken);
  if (!job) {
    return new Response("Forbidden or expired job", { status: 403 });
  }

  const rangeHeader = request.headers.get("Range");
  if (rangeHeader) {
    const parsed = parseSingleByteRange(rangeHeader, job.bytes);
    if (!parsed) {
      return new Response("Invalid Range", {
        status: 416,
        headers: { "Content-Range": `bytes */${job.bytes}` },
      });
    }
    const obj = await env.PRINT_BUCKET.get(job.r2_key, {
      range: { offset: parsed.offset, length: parsed.length },
    });
    if (!obj) return new Response("Not Found", { status: 404 });

    const headers = new Headers();
    obj.writeHttpMetadata(headers);
    headers.set("Content-Range", `bytes ${parsed.offset}-${parsed.end}/${job.bytes}`);
    headers.set("Content-Length", String(parsed.length));
    headers.set("Accept-Ranges", "bytes");
    return new Response(obj.body, { status: 206, headers });
  }

  const obj = await env.PRINT_BUCKET.get(job.r2_key);
  if (!obj) return new Response("Not Found", { status: 404 });

  const headers = new Headers();
  obj.writeHttpMetadata(headers);
  headers.set("Content-Length", String(obj.size));
  headers.set("Accept-Ranges", "bytes");
  return new Response(obj.body, { status: 200, headers });
}

async function handleJobAck(request: Request, env: Env, jobId: string): Promise<Response> {
  if (!verifyBearer(request, env.ESP32_DEVICE_SECRET)) {
    return new Response("Unauthorized", { status: 401 });
  }

  const body = (await request.json()) as {
    ok?: boolean;
    ippStatus?: number;
    error?: string;
  };
  await getHubStub(env).ackJob(
    jobId,
    Boolean(body.ok),
    Number(body.ippStatus ?? 0),
    body.error ?? ""
  );
  return Response.json({ ok: true });
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const url = new URL(request.url);

    if (request.method === "POST" && url.pathname === "/telegram") {
      return handleTelegramWebhook(request, env);
    }

    if (request.method === "POST" && url.pathname === "/api/print") {
      return handleApiPrint(request, env);
    }

    if (request.method === "GET" && url.pathname === "/ws") {
      if (!verifyBearer(request, env.ESP32_DEVICE_SECRET)) {
        return new Response("Unauthorized", { status: 401 });
      }
      if (request.headers.get("Upgrade") !== "websocket") {
        return new Response("Expected Upgrade: websocket", { status: 426 });
      }
      return getHubStub(env).fetch(request);
    }

    const jobAckMatch = /^\/jobs\/([a-z0-9]+)\/ack$/i.exec(url.pathname);
    if (request.method === "POST" && jobAckMatch) {
      return handleJobAck(request, env, jobAckMatch[1]);
    }

    const jobGetMatch = /^\/jobs\/([a-z0-9]+)$/i.exec(url.pathname);
    if (request.method === "GET" && jobGetMatch) {
      return handleJobDownload(request, env, jobGetMatch[1]);
    }

    if (request.method === "GET" && url.pathname === "/health") {
      const status = await getHubStub(env).getStatus();
      return Response.json({ ok: true, ...status });
    }

    return new Response("Not Found", { status: 404 });
  },
} satisfies ExportedHandler<Env>;

// =====================================================================
// Durable Object: Persistent SQLite Queue + WebSocket Hibernation Hub
// =====================================================================
export class PrinterHub extends DurableObject<Env> {
  constructor(ctx: DurableObjectState, env: Env) {
    super(ctx, env);

    // Zero-cost edge reply for CGNAT app keepalives without waking the DO
    this.ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"));

    ctx.blockConcurrencyWhile(async () => {
      this.ctx.storage.sql.exec(`
        CREATE TABLE IF NOT EXISTS jobs (
          id TEXT PRIMARY KEY,
          r2_key TEXT NOT NULL,
          token TEXT NOT NULL,
          mime TEXT NOT NULL,
          bytes INTEGER NOT NULL,
          chat_id TEXT,
          status TEXT NOT NULL,
          attempts INTEGER NOT NULL DEFAULT 0,
          error TEXT,
          created_at INTEGER NOT NULL,
          updated_at INTEGER NOT NULL
        );
      `);
    });
  }

  private getActiveSocket(): WebSocket | null {
    const sockets = this.ctx.getWebSockets();
    return sockets.length > 0 ? sockets[sockets.length - 1] : null;
  }

  async fetch(_request: Request): Promise<Response> {
    // Close any stale half-open sockets left behind by CGNAT IP rotation
    for (const old of this.ctx.getWebSockets()) {
      try {
        old.close(1000, "replaced");
      } catch {
        // Ignore already-closed sockets
      }
    }

    const pair = new WebSocketPair();
    const [client, server] = Object.values(pair);

    this.ctx.acceptWebSocket(server);
    server.serializeAttachment({ connectedAt: Date.now() });

    return new Response(null, { status: 101, webSocket: client });
  }

  async webSocketMessage(_ws: WebSocket, raw: string | ArrayBuffer): Promise<void> {
    if (typeof raw !== "string") return;

    let msg: { type?: string; jobId?: string; ok?: boolean; ippStatus?: number; error?: string };
    try {
      msg = JSON.parse(raw);
    } catch {
      return;
    }

    if (msg.type === "READY") {
      // If a prior socket dropped mid-job, re-queue un-ACKed dispatched jobs up to MAX_ATTEMPTS
      const now = Date.now();
      this.ctx.storage.sql.exec(
        `UPDATE jobs SET status = 'queued', updated_at = ?
         WHERE status = 'dispatched' AND attempts < ?`,
        now,
        MAX_ATTEMPTS
      );
      this.ctx.storage.sql.exec(
        `UPDATE jobs SET status = 'failed', error = 'max_attempts_exceeded', updated_at = ?
         WHERE status = 'dispatched' AND attempts >= ?`,
        now,
        MAX_ATTEMPTS
      );
      await this.dispatchNext();
      return;
    }

    if (msg.type === "ACK" && msg.jobId) {
      await this.ackJob(
        msg.jobId,
        Boolean(msg.ok),
        Number(msg.ippStatus ?? 0),
        msg.error ?? ""
      );
    }
  }

  async webSocketClose(ws: WebSocket, code: number, reason: string): Promise<void> {
    try {
      ws.close(code, reason);
    } catch {
      // Ignore close errors
    }
  }

  async webSocketError(ws: WebSocket): Promise<void> {
    try {
      ws.close(1011, "socket_error");
    } catch {
      // Ignore close errors
    }
  }

  // ---------------- RPC Methods ----------------
  async enqueueJob(job: {
    id: string;
    r2Key: string;
    token: string;
    mime: string;
    bytes: number;
    chatId: string | null;
  }): Promise<{ printerOnline: boolean; queueDepth: number }> {
    const now = Date.now();
    this.ctx.storage.sql.exec(
      `INSERT INTO jobs (id, r2_key, token, mime, bytes, chat_id, status, attempts, created_at, updated_at)
       VALUES (?, ?, ?, ?, ?, ?, 'queued', 0, ?, ?)`,
      job.id,
      job.r2Key,
      job.token,
      job.mime,
      job.bytes,
      job.chatId,
      now,
      now
    );

    await this.dispatchNext();
    const status = await this.getStatus();
    return {
      printerOnline: status.online,
      queueDepth: status.queued + status.dispatched,
    };
  }

  async verifyJobToken(
    jobId: string,
    token: string
  ): Promise<{ r2_key: string; mime: string; bytes: number } | null> {
    if (!token) return null;
    const rows = this.ctx.storage.sql
      .exec<JobRow>(
        `SELECT r2_key, token, mime, bytes FROM jobs
         WHERE id = ? AND status IN ('queued', 'dispatched') LIMIT 1`,
        jobId
      )
      .toArray();
    if (rows.length === 0) return null;

    const row = rows[0];
    if (!safeEqual(token, row.token)) return null;
    return { r2_key: row.r2_key, mime: row.mime, bytes: row.bytes };
  }

  async ackJob(jobId: string, ok: boolean, ippStatus: number, errText: string): Promise<void> {
    const rows = this.ctx.storage.sql
      .exec<JobRow>(`SELECT id, r2_key, chat_id, status FROM jobs WHERE id = ? LIMIT 1`, jobId)
      .toArray();
    if (rows.length === 0) return;

    const row = rows[0];
    if (row.status === "done" || row.status === "failed") return;

    const nextStatus: JobStatus = ok ? "done" : "failed";
    this.ctx.storage.sql.exec(
      `UPDATE jobs SET status = ?, error = ?, updated_at = ? WHERE id = ?`,
      nextStatus,
      ok ? null : errText || `ipp_0x${ippStatus.toString(16)}`,
      Date.now(),
      jobId
    );

    await this.env.PRINT_BUCKET.delete(row.r2_key);

    if (row.chat_id) {
      const msg = ok
        ? `Job #${jobId} printed successfully (IPP 0x${ippStatus.toString(16).padStart(4, "0")}).`
        : `Job #${jobId} failed: ${errText || `IPP 0x${ippStatus.toString(16)}`}`;
      await sendTelegramMessage(this.env, row.chat_id, msg);
    }

    await this.dispatchNext();
  }

  async getStatus(): Promise<{ online: boolean; queued: number; dispatched: number }> {
    const counts = this.ctx.storage.sql
      .exec<{ status: string; cnt: number }>(
        `SELECT status, COUNT(*) as cnt FROM jobs WHERE status IN ('queued', 'dispatched') GROUP BY status`
      )
      .toArray();

    let queued = 0;
    let dispatched = 0;
    for (const r of counts) {
      if (r.status === "queued") queued = r.cnt;
      if (r.status === "dispatched") dispatched = r.cnt;
    }
    return {
      online: this.getActiveSocket() !== null,
      queued,
      dispatched,
    };
  }

  private async dispatchNext(): Promise<void> {
    const ws = this.getActiveSocket();
    if (!ws) return;

    const inFlight = this.ctx.storage.sql
      .exec<{ cnt: number }>(`SELECT COUNT(*) as cnt FROM jobs WHERE status = 'dispatched'`)
      .one();
    if (inFlight.cnt > 0) return;

    const next = this.ctx.storage.sql
      .exec<JobRow>(
        `SELECT id, token, mime, bytes FROM jobs
         WHERE status = 'queued' ORDER BY created_at ASC LIMIT 1`
      )
      .toArray();
    if (next.length === 0) return;

    const job = next[0];
    this.ctx.storage.sql.exec(
      `UPDATE jobs SET status = 'dispatched', attempts = attempts + 1, updated_at = ? WHERE id = ?`,
      Date.now(),
      job.id
    );

    try {
      ws.send(
        JSON.stringify({
          type: "JOB",
          id: job.id,
          url: `/jobs/${job.id}`,
          token: job.token,
          mime: job.mime,
          bytes: job.bytes,
        })
      );
    } catch (err) {
      console.error("Failed to push job on WebSocket:", err);
      this.ctx.storage.sql.exec(
        `UPDATE jobs SET status = 'queued', updated_at = ? WHERE id = ?`,
        Date.now(),
        job.id
      );
    }
  }
}