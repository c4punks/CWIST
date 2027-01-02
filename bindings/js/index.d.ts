/// <reference types="node" />

/** One HTTP request. A copy: it stays valid after the response was sent. */
export class Request {
  private constructor();
  readonly method: string;
  readonly path: string;
  /** "HTTP/1.0", "HTTP/1.1" or "HTTP/2". */
  readonly httpVersion: string;
  /** Values of the `:name` segments of the route. */
  readonly params: Record<string, string>;
  /** Raw body; empty when the request has none. */
  readonly body: Buffer;
  readonly query: URLSearchParams;
  /** Headers by lower-case name. Repeated ones are joined with ", " ("; " for Cookie). */
  readonly headers: Record<string, string | undefined>;
  /** Cookies by name, percent-decoded. The first one of a name wins. */
  readonly cookies: Record<string, string | undefined>;
  /** Header `name` in any case. */
  get(name: string): string | undefined;
  /** Body as UTF-8 text. */
  text(): string;
  /** Body parsed as JSON. Throws SyntaxError when it is not JSON. */
  json(): unknown;
}

export interface CookieOptions {
  /** "/" by default. */
  path?: string;
  domain?: string;
  httpOnly?: boolean;
  secure?: boolean;
  /** "None" needs `secure`. */
  sameSite?: 'Strict' | 'Lax' | 'None';
}

export interface SetCookieOptions extends CookieOptions {
  /** Lifetime in seconds, more than 0. Without it and `expires` the cookie ends with the session. */
  maxAge?: number;
  expires?: Date;
  /** Needs `secure`. */
  partitioned?: boolean;
}

/** The answer to one request. It may be sent after the handler returned. */
export class Response {
  private constructor();
  /** True once the response was sent. */
  readonly sent: boolean;
  readonly statusCode: number;
  /** Sets the status code (200 to 599). */
  status(code: number): this;
  /** Sets a header, replacing earlier values of the same name. */
  set(name: string, value: string | number): this;
  /** Adds one more value for a header, such as a second Set-Cookie. */
  append(name: string, value: string | number): this;
  /** Adds a cookie. The value is percent-encoded. Throws TypeError for options CWIST refuses. */
  cookie(name: string, value: string | number | boolean, options?: SetCookieOptions): this;
  /** Deletes a cookie. `path` and `domain` must be those it was set with. */
  clearCookie(name: string, options?: CookieOptions): this;
  /** First value of a header set on this response. */
  get(name: string): string | undefined;
  /**
   * Sends the response: a string (text/plain by default), a Buffer or
   * Uint8Array (application/octet-stream), any other value as JSON, or
   * nothing for an empty body.
   */
  send(body?: unknown): this;
  /** Sends `value` as JSON. */
  json(value: unknown): this;
}

/** A handler that throws, or whose promise rejects, answers 500 (see `App.onError`). */
export type Handler = (req: Request, res: Response) => unknown;

/** `next()` runs the next middleware or the handler; `next(error)` fails the request. */
export type Middleware = (req: Request, res: Response, next: (error?: unknown) => void) => unknown;

export type ErrorHandler = (error: unknown, req: Request, res: Response) => unknown;

export type Method = 'GET' | 'POST' | 'PUT' | 'DELETE' | 'PATCH' | 'HEAD' | 'OPTIONS';

export interface ListenOptions {
  /**
   * Seconds a stop waits for open requests, 0 to 3600. The default is
   * CWIST_DRAIN_TIMEOUT from the environment, or 5.
   */
  drainTimeout?: number;
  /**
   * By default SIGTERM and SIGINT stop the server like `close()`. Listeners
   * of the application for them are called too. False leaves both signals to
   * the application. A server in a worker thread always leaves them to the main
   * thread.
   */
  signals?: boolean;
}

/** A CWIST application: routes and one HTTP server. */
export class App {
  /** Adds a route. `path` may hold `:name` segments. */
  route(method: Method, path: string, handler: Handler): this;
  get(path: string, handler: Handler): this;
  post(path: string, handler: Handler): this;
  put(path: string, handler: Handler): this;
  delete(path: string, handler: Handler): this;
  patch(path: string, handler: Handler): this;
  /**
   * Adds a middleware. All of them run in the order they were added, before
   * the handler of every route and of `onStatus`.
   */
  use(middleware: Middleware): this;
  /**
   * Sets the handler for what a middleware or handler throws or rejects with.
   * The response starts with status 500.
   */
  onError(handler: ErrorHandler): this;
  /**
   * Sets the handler for a status CWIST answers itself: 404 for an unknown
   * path, 405 for a known path with another method. The response starts with
   * that status, and for 405 with the `Allow` header.
   */
  onStatus(status: 404 | 405, handler: Handler): this;
  /**
   * Serves the files of `directory` below `prefix`. CWIST does it without
   * calling JavaScript, so middleware does not run for them.
   */
  static(prefix: string, directory: string, options?: { cacheControl?: string }): this;
  /**
   * Adds GET /healthz and /ready, which report what `health.set` was told (200,
   * or 503 when a status is not "ok"), and GET /live, which only tells that the
   * server answers. CWIST serves them without calling JavaScript.
   */
  health(): this;
  /**
   * Limits each client address to `requestsPerMinute`. Above that CWIST answers
   * 429 with Retry-After, without calling JavaScript. At most 8 in a process.
   */
  rateLimit(requestsPerMinute: number): this;
  /**
   * Serves HTTPS instead of HTTP, with the PEM files `certificate` (the chain)
   * and `key`. `http2: true` also offers HTTP/2 to clients.
   */
  useHttps(certificate: string, key: string, options?: { http2?: boolean }): this;
  /**
   * Replaces the certificate and key of `useHttps`, also while the server runs.
   * Open connections keep the old certificate. When the new files cannot be
   * used it throws, and the old ones stay.
   */
  reloadTls(certificate: string, key: string): this;
  /** Also accepts HTTP/2 without TLS (h2c). For HTTPS, see `useHttps`. */
  useHttp2(): this;
  /**
   * Starts the server on `port` (0 picks a free one). Resolves with the port
   * once connections are accepted; rejects when the port cannot be bound.
   */
  listen(port: number, options?: ListenOptions): Promise<number>;
  /**
   * Stops accepting connections, waits for open requests (up to the
   * `drainTimeout` of `listen`) and resolves when the server has stopped.
   */
  close(): Promise<void>;
  /** Resolves when the server has stopped, by close() or a signal. */
  readonly closed: Promise<void>;
}

/** Creates an App. */
export function createApp(): App;

export type JwtAlgorithm = 'HS256' | 'ES256' | 'RS256' | 'EdDSA';

/** JSON Web Tokens. The key is the secret for HS256 and a PEM key for the others. */
export const jwt: {
  /**
   * Signs `payload` with a secret or a PEM private key. One of `expiresIn` and
   * an `exp` claim in the payload is required, so a token cannot lose its
   * expiry by accident.
   */
  sign(payload: object, key: string, options?: {
    /** "HS256" by default. */
    algorithm?: JwtAlgorithm;
    /** Lifetime in seconds. Null makes a token that never expires. */
    expiresIn?: number | null;
    /** The `kid` header. ES256 and EdDSA only. */
    keyId?: string;
  }): string;
  /**
   * Checks the signature, `exp` and `nbf`, and the claims named in the options.
   * Returns the payload, or null when a check fails.
   */
  verify(token: unknown, key: string, options?: {
    /** "HS256" by default. A token with another algorithm fails. */
    algorithm?: JwtAlgorithm;
    /** Seconds of clock difference to accept. Not for RS256. */
    leeway?: number;
    issuer?: string;
    audience?: string;
    subject?: string;
  }): Record<string, unknown> | null;
};

/** Thrown when a template cannot be rendered. */
export interface TemplateError extends Error {
  code: 'INVALID_ARGUMENT' | 'UNCLOSED_TAG' | 'UNCLOSED_BLOCK' | 'DEPTH' | 'IO' | 'NO_MEMORY' |
    'FORBIDDEN';
  /** Byte where the tag with the error starts. */
  offset: number;
  /** The file with the error, unless it is the string given to `render`. */
  file?: string;
}

export interface TemplateOptions {
  /**
   * Directory that every `{% include %}` must stay inside. For `render` it is
   * also where relative includes start.
   */
  includeRoot?: string;
}

/** HTML templates: `{{ name }}` (escaped), `{% if %}`, `{% for %}`, `{% include %}` and more. */
export const template: {
  /** Renders the template `source` with the members of `data`. */
  render(source: string, data?: object, options?: TemplateOptions): string;
  /** Renders the template in `file`. Reads it, and its includes, each time. */
  renderFile(file: string, data?: object, options?: TemplateOptions): string;
};

/** "int" is a whole number that a double holds exactly; "float" is any number. */
export type SchemaType = 'string' | 'int' | 'float' | 'bool' | 'object' | 'array';

export interface SchemaField {
  type: SchemaType;
  /** True by default. */
  required?: boolean;
  /** Other names that `heal` renames to this field, at most 8. */
  aliases?: string[];
}

export interface FieldError {
  /** Name of the field, or "(root)" for the whole text. */
  field: string;
  message: string;
}

/** Thrown by `Schema.parse`. */
export class SchemaError extends Error {
  readonly errors: FieldError[];
}

/** The fields a JSON object must have, and their types. Other fields are allowed. */
export class Schema {
  /** A type alone, such as `{ id: 'int' }`, makes a required field. */
  constructor(fields: Record<string, SchemaType | SchemaField>);
  /** What is wrong with `value`, at most 32 errors; empty when it fits. */
  check(value: unknown): FieldError[];
  /** Parses JSON text and checks it. Throws a SchemaError when it does not fit. */
  parse(text: string | Buffer): Record<string, unknown>;
  /**
   * Repairs JSON text: syntax such as a trailing comma or a missing bracket,
   * names that are an alias or spelled differently, and values of another type
   * such as "42". It does not check that the value fits: pass it to `check`.
   * `value` is undefined when the text cannot be repaired.
   */
  heal(text: string | Buffer): { value: unknown; changed: boolean; log: string };
}

export type HealthStatus = 'ok' | 'degraded' | 'fail';

/** The health report of the process, served by the routes of `app.health()`. */
export const health: {
  /** Adds the check `name`, at most 16, or changes its status. */
  set(name: string, status: HealthStatus): void;
  /** Removes the check `name`. Returns whether it was there. */
  delete(name: string): boolean;
};

/* Data & messaging (src/db.c, src/messaging.c) */
export class Db {
  constructor(path: string, options?: { readOnly?: boolean });
  exec(sql: string): void;
  execParams(sql: string, params?: Array<string | null | undefined>): void;
  query(sql: string): unknown;
  queryParams(sql: string, params?: Array<string | null | undefined>): unknown;
  close(): void;
}
export class DbPool {
  constructor(path: string, size?: number);
  acquire(timeoutMs?: number): Db;
  release(db: Db): void;
  readonly inUse: number;
  exec(sql: string): void;
  execParams(sql: string, params?: Array<string | null | undefined>): void;
  query(sql: string): unknown;
  queryParams(sql: string, params?: Array<string | null | undefined>): unknown;
  close(): void;
}
export class Postgres {
  constructor(conninfo?: string);
  connect(conninfo: string): this;
  disconnect(): void;
  readonly connected: boolean;
  setTimeout(ms: number): void;
  ping(): boolean;
  begin(): void;
  commit(): void;
  rollback(): void;
  exec(sql: string): unknown;
  execParams(sql: string, params?: Array<string | null | undefined>): unknown;
  lastError(): string;
}
export class MySql {
  constructor(options?: Record<string, unknown>);
  connect(options: Record<string, unknown>): this;
  disconnect(): void;
  readonly connected: boolean;
  ping(): boolean;
  begin(): void;
  commit(): void;
  rollback(): void;
  exec(sql: string): unknown;
  execParams(sql: string, params?: Array<string | null | undefined>): unknown;
  lastError(): string;
}
export const migrate: {
  up(db: Db, migrations: unknown[]): number;
  down(db: Db, migrations: unknown[], targetVersion?: number): number;
  version(db: Db): number;
};
export function nukeDb(options: Record<string, unknown>): { db: Db; forceDiskMode(): void; close(): void };
export function cryptSeal(data: Buffer | string, key: Buffer): Buffer;
export function cryptOpen(blob: Buffer, key: Buffer): Buffer;

export class Redis {
  constructor(host?: string, port?: number, timeoutMs?: number);
  setTimeout(ms: number): void;
  auth(password: string): void;
  select(db: number): void;
  ping(): string | null;
  get(key: string): string | null;
  set(key: string, value: string): void;
  setex(key: string, ttlSeconds: number, value: string): void;
  del(key: string): number;
  command(cmd: string): unknown;
  commandArgv(args: string[]): unknown;
  close(): void;
}
export class RedisPool {
  constructor(host: string, port: number, size?: number);
  setAuth(password: string): void;
  setDb(db: number): void;
  get(key: string): string | null;
  set(key: string, value: string): void;
  setex(key: string, ttlSeconds: number, value: string): void;
  del(key: string): number;
  commandArgv(args: string[], timeoutMs?: number): unknown;
  close(): void;
}
export class Nats {
  constructor(url: string);
  publish(subject: string, payload: Buffer | string): void;
  flush(timeoutMs?: number): void;
  close(): void;
}
export class JobQueue {
  static redis(redis: Redis, name: string, options?: Record<string, unknown>): JobQueue;
  static nats(nats: Nats, name: string, options?: Record<string, unknown>): JobQueue;
  enqueue(type: string, payload: Buffer | string, options?: Record<string, unknown>): string;
  enqueueDelayed(type: string, payload: Buffer | string, delayMs: number, options?: Record<string, unknown>): string;
  claim(timeoutMs?: number): { id: string; type: string; payload: Buffer; attempts: number; ack(): void; nack(reason?: string): void; extendLease(ms?: number): void } | null;
  deadCount(): number;
  replayDead(limit?: number): number;
  close(): void;
}

/* Security, client, proxy & platform (src/security.c, src/client.c, src/platform.c) */
export const waf: {
  isSafe(input: string): boolean;
  addRule(pattern: string): void;
  setAuditMode(auditOnly: boolean): void;
  sanitizeHtml(input: string): string;
};
export const csrf: {
  rotateToken(options: { secret: string; cookie?: string }): { token: string; setCookie: string };
};
export const session: {
  create(options?: Record<string, unknown>): unknown;
  createManager(capacity: number): unknown;
};
export const crypto: {
  generateHashSeed(): Buffer;
  siphash24(data: Buffer | string, key16: Buffer): bigint;
  sha256(data: Buffer | string): Buffer;
  hmacSha256(key: Buffer | string, data: Buffer | string): Buffer;
};
export const seqAuth: {
  createContext(key32: Buffer, sessionId16: Buffer, replayWindow?: number): unknown;
  random(length: number): Buffer;
  split(data: Buffer, chunkPayloadSize: number): Buffer[];
};
export class HttpClient {
  constructor();
  setTimeout(ms: number): void;
  setConnectTimeout(ms: number): void;
  setFollowRedirects(follow: boolean): void;
  enableAltsvc(enable: boolean): void;
  setAltsvcDb(path: string): void;
  setPoolSize(size: number): void;
  getPoolSize(): number;
  setProxy(url: string): void;
  setCaBundle(path: string): void;
  setFileRoot(root: string): void;
  request(options: Record<string, unknown>): { status: number; headers: Record<string, string>; rawHeaders: Array<[string, string]>; body: Buffer };
  get(url: string, headers?: Record<string, string>): { status: number; headers: Record<string, string>; rawHeaders: Array<[string, string]>; body: Buffer };
  post(url: string, body?: Buffer | string, headers?: Record<string, string>): { status: number; headers: Record<string, string>; rawHeaders: Array<[string, string]>; body: Buffer };
  close(): void;
}
export const multipart: {
  extractBoundary(contentType: string): string | null;
  parse(body: Buffer | string, boundary: string): Array<{ name: string; filename?: string; contentType?: string; data: Buffer }>;
};
export const query: {
  parse(rawQuery: string): Record<string, string | string[]>;
};
export const proxy: {
  route(app: App, prefix: string, target: string): void;
  routeAddUpstream(app: App, prefix: string, target: string): void;
  portForward(port: number, targetHost: string, targetPort: number): void;
  tcpForward(port: number, targetHost: string, targetPort: number): void;
  udpForward(port: number, targetHost: string, targetPort: number): void;
  reset(): void;
};
export const metrics: {
  IDS: Record<string, number>;
  renderPrometheus(): string;
  reset(): void;
  inc(id: number): void;
  add(id: number, delta: number): void;
  set(id: number, value: number): void;
  observe(id: number, value: number): void;
  load(id: number): number;
};
export const config: {
  create(): unknown;
};
export const logger: {
  LEVELS: Record<string, number>;
  create(name?: string): unknown;
  asyncStart(bufferBytes?: number): void;
  asyncFlush(): void;
  asyncStop(): void;
  asyncActive(): boolean;
};
export const sysInfo: {
  getAvailableRam(): number;
  isRamCritical(thresholdBytes?: number): boolean;
  fastMonotonicSec(): number;
};
export const color: {
  hexToRgb(hex: string): { r: number; g: number; b: number };
  rgbToHex(r: number, g: number, b: number): string;
  rgbToHsl(r: number, g: number, b: number): { h: number; s: number; l: number };
  hslToRgb(h: number, s: number, l: number): { r: number; g: number; b: number };
  minifyCss(css: string): string;
};
export const graphql: {
  createSchema(): unknown;
  execute(request: string, options?: { queries?: Record<string, unknown>; mutations?: Record<string, unknown> }): unknown;
};
export const protobuf: {
  zigzagEncode(value: number | bigint): bigint;
  zigzagDecode(value: number | bigint): bigint;
};
