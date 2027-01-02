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
  /** Needs `secure`. */
  partitioned?: boolean;
}

export interface SetCookieOptions extends CookieOptions {
  /** Lifetime in seconds, more than 0. Without it and `expires` the cookie ends with the session. */
  maxAge?: number;
  expires?: Date;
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
  /** Deletes a cookie. `path`, `domain` and `partitioned` must be those it was set with. */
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
  /** Registers a synchronous server-side WebSocket route. */
  ws(path: string, handler: (conn: RealtimeSyncWs, req: unknown) => unknown, opts?: number): this;
  /** Registers a non-blocking reactor WebSocket route. */
  wsAsync(path: string, handlers: {
    onOpen?: (conn: RealtimeAsyncWs, req: unknown) => void;
    onMessage: (conn: RealtimeAsyncWs, frame: { fin: boolean; opcode: number; payload: Buffer }) => void;
    onClose?: (conn: RealtimeAsyncWs) => void;
  }): this;
  /** Registers a live Server-Sent Events streaming route. */
  sse(path: string, handler: (req: unknown, stream: RealtimeSseStream) => unknown): this;
  /** Mounts a GraphQL subscription WebSocket endpoint on `path`. */
  graphqlWs(path: string, endpoint: GraphqlWsEndpoint): this;
  /** Registers a gRPC unary handler. */
  grpcUnary(service: string, method: string, handler: (req: unknown, msg: Buffer, reply: (payload: Buffer | string | null, status?: number, message?: string | null) => void) => unknown): number;
  /** Registers a gRPC streaming handler. */
  grpcStream(service: string, method: string, handler: (req: unknown, stream: RealtimeGrpcStream) => unknown): number;
  /** Registers the process-wide WebTransport session handler. */
  useWebTransport(handler: ((req: unknown, session: RealtimeWtSession, reply: (status?: number) => void) => unknown) | null): this;
  /** Sets the native CWIST error handler. */
  setNativeErrorHandler(handler: ((req: unknown, status: number, reply: (body: Buffer | string, status?: number, contentType?: string | null) => void) => unknown) | null): this;
  /** Mounts an auto-managed RDBMS runtime on this app. */
  mountRdbms(provider: number, port: number): boolean;
  /** Dispatches a raw HTTP request buffer through this app in memory. */
  dispatchMemory(rawRequest: Buffer | string | Uint8Array): Buffer;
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
  destroy(timeoutMs?: number): boolean;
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
  setClientCert(certPath: string, keyPath: string): this;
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

/* Realtime: WebSocket, SSE, GraphQL WS, gRPC, Protobuf, WebRTC, LiveMsg (src/realtime.c) */
export type BinaryPayload = string | Buffer | Uint8Array;

export const WS_OPCODE: Readonly<{
  CONTINUATION: 0x0;
  TEXT: 0x1;
  BINARY: 0x2;
  CLOSE: 0x8;
  PING: 0x9;
  PONG: 0xa;
}>;

export const GRPC_STATUS: Readonly<{
  OK: 0;
  CANCELLED: 1;
  UNKNOWN: 2;
  INVALID_ARGUMENT: 3;
  DEADLINE_EXCEEDED: 4;
  NOT_FOUND: 5;
  ALREADY_EXISTS: 6;
  PERMISSION_DENIED: 7;
  RESOURCE_EXHAUSTED: 8;
  FAILED_PRECONDITION: 9;
  ABORTED: 10;
  OUT_OF_RANGE: 11;
  UNIMPLEMENTED: 12;
  INTERNAL: 13;
  UNAVAILABLE: 14;
  DATA_LOSS: 15;
  UNAUTHENTICATED: 16;
}>;

export const GRPC_LB_POLICY: Readonly<{
  PICK_FIRST: 0;
  ROUND_ROBIN: 1;
}>;

export const GRPC_CHANNEL_STATE: Readonly<{
  IDLE: 0;
  CONNECTING: 1;
  READY: 2;
  TRANSIENT_FAILURE: 3;
  SHUTDOWN: 4;
}>;

export const PB_WIRE_TYPE: Readonly<{
  VARINT: 0;
  BIT64: 1;
  LEN: 2;
  BIT32: 5;
}>;

export const WEBRTC_DATA_TYPE: Readonly<{
  BINARY: 0;
  STRING: 1;
}>;

export const LIVEMSG_TRANSPORT: Readonly<{
  WS: 1;
  WEBRTC: 2;
}>;

export const LIVEMSG_CODEC: Readonly<{
  RAW: 0;
  JSON: 1;
}>;

export interface RawHttpRequestInfo {
  method: string;
  path: string;
  query: string;
  version: string;
  headers: Record<string, string>;
}

export interface RawHttpResponseObject {
  status: number;
  headers: Record<string, string>;
  body: Buffer;
  rawResponse: string | null;
}

export interface WsUpgradeResponseObject extends RawHttpResponseObject {
  ok: boolean;
}

export interface WebSocketFrame {
  fin: boolean;
  opcode: number;
  payload: Buffer;
}

export interface SseEvent {
  event?: string | null;
  id?: string | null;
  retryMs?: number;
  data?: string | null;
}

export interface GraphqlSchemaSpec {
  query?: Record<string, unknown> | null;
  mutation?: Record<string, unknown> | null;
}

export interface GraphqlParsedSubscription {
  field: string;
  args: unknown;
}

export interface GrpcMessage {
  compressed: boolean;
  data: Buffer;
}

export interface GrpcDecodedMessageResult {
  message: GrpcMessage;
  offset: number;
}

export interface GrpcCallStatus {
  status: number;
  message: string | null;
}

export interface GrpcUnaryResult extends GrpcCallStatus {
  response: Buffer | null;
}

export interface GrpcClientOptions {
  authority?: string | null;
  tlsServerName?: string | null;
  useTls?: boolean;
  verifyPeer?: number;
  connectTimeoutMs?: number | bigint;
}

export interface GrpcRetryPolicy {
  maxAttempts?: number;
  initialBackoffMs?: number | bigint;
  maxBackoffMs?: number | bigint;
  backoffMultiplier?: number;
  retryableStatusMask?: number;
}

export interface GrpcRetryThrottle {
  maxTokens?: number;
  tokenRatio?: number;
}

export interface GrpcChannelOptions {
  authority?: string | null;
  useTls?: boolean;
  verifyPeer?: number;
  connectTimeoutMs?: number | bigint;
  lbPolicy?: number;
  perRpcBufferLimit?: number | bigint;
  waitForReady?: boolean;
  retryPolicy?: GrpcRetryPolicy | null;
  retryThrottle?: GrpcRetryThrottle | null;
}

export interface ProtoField {
  number: number;
  wireType: number;
  varint: bigint;
  bytes: Buffer | null;
  len: number;
}

export interface LiveMsgOptions {
  transport?: number;
  codec?: number;
  port?: number;
  udpPort?: number;
  wsPath?: string | null;
  signalingPath?: string | null;
}

export function websocketUpgradeResponse(
  rawRequest: BinaryPayload,
  allowedOrigins?: string[] | null
): WsUpgradeResponseObject;

export class WebSocketConnection {
  private constructor();
  static upgrade(
    rawRequest: BinaryPayload,
    clientFd: number,
    allowedOrigins?: string[] | null
  ): WebSocketConnection;
  readonly destroyed: boolean;
  request(): RawHttpRequestInfo | null;
  send(opcode: number, data: BinaryPayload): number;
  sendFragments(opcode: number, fragments: BinaryPayload[]): number;
  sendSequenced(data: BinaryPayload, chunkPayloadSize: number): number;
  receive(): WebSocketFrame | null;
  receiveSequenced(): Buffer | null;
  close(): void;
  destroy(): void;
}

export class SseResponse {
  constructor();
  readonly destroyed: boolean;
  event(
    event: string | null,
    data: string | null,
    id?: string | null,
    retryMs?: number
  ): this;
  comment(comment: string): this;
  write(ev: SseEvent): this;
  toObject(): RawHttpResponseObject;
  destroy(): void;
}

export class GraphqlEventSource {
  constructor();
  readonly destroyed: boolean;
  addTopic(topic: string): boolean;
  destroy(): void;
}

export function graphqlParseSubscription(
  query: string,
  variables?: string | object | null
): GraphqlParsedSubscription | null;
export function graphqlPublish(topic: string, payload?: string | object | null): number;
export function graphqlServe(
  rawRequest: BinaryPayload,
  spec?: GraphqlSchemaSpec | null
): RawHttpResponseObject;
export function graphqlWsUpgradeResponse(
  rawRequest: BinaryPayload,
  allowedOrigins?: string[] | null
): WsUpgradeResponseObject;
export function graphqlWsUpgrade(
  rawRequest: BinaryPayload,
  clientFd: number,
  allowedOrigins?: string[] | null
): boolean;

export class GraphqlWsEndpoint {
  constructor(spec?: GraphqlSchemaSpec | null);
  readonly destroyed: boolean;
  setMaxOperations(max: number): void;
  addSubscription(field: string, topics: string[]): boolean;
  destroy(): void;
}

export function grpcEncodeMessage(payload: BinaryPayload, compressed?: boolean): Buffer;
export function grpcDecodeMessage(frame: BinaryPayload): GrpcMessage | null;
export function grpcDecodeNextMessage(
  frames: BinaryPayload,
  offset?: number | bigint
): GrpcDecodedMessageResult | null;
export function grpcParseTimeout(value: string): bigint | null;
export function grpcMetadataGet(rawRequest: BinaryPayload, key: string): string | null;
export function grpcMetadataGetBinary(rawRequest: BinaryPayload, key: string): Buffer | null;
export function grpcBuildResponse(
  status: number,
  message: string | null | undefined,
  payload?: BinaryPayload
): RawHttpResponseObject;
export function grpcBuildError(status: number, message?: string | null): RawHttpResponseObject;

export class GrpcDecoder {
  constructor(maxMessageSize?: number | bigint);
  readonly destroyed: boolean;
  feed(chunk: BinaryPayload): GrpcMessage[];
  destroy(): void;
}

export class GrpcCall {
  private constructor();
  readonly destroyed: boolean;
  awaitHeaders(): number;
  committed(): boolean;
  refused(): boolean;
  retryPushbackMs(): number | null;
  status(): number;
  recv(): GrpcMessage | null;
  finish(): GrpcCallStatus;
  cancel(): void;
  destroy(): void;
}

export class GrpcClient {
  constructor(host: string, port: number, options?: GrpcClientOptions | null);
  static connect(host: string, port: number, options?: GrpcClientOptions | null): GrpcClient;
  readonly closed: boolean;
  dead(): boolean;
  startCall(
    method: string,
    request?: BinaryPayload,
    timeoutMs?: number | bigint,
    previousAttempts?: number
  ): GrpcCall;
  close(): void;
}

export class GrpcChannelCall {
  private constructor();
  readonly destroyed: boolean;
  recv(): GrpcMessage | null;
  finish(): GrpcCallStatus;
  cancel(): void;
  attempts(): number;
  destroy(): void;
}

export class GrpcChannel {
  constructor(target: string, options?: GrpcChannelOptions | null);
  static connect(target: string, options?: GrpcChannelOptions | null): GrpcChannel;
  readonly closed: boolean;
  getState(): number;
  applyServiceConfig(configOrJson: string | object): void;
  startCall(
    method: string,
    request?: BinaryPayload,
    timeoutMs?: number | bigint
  ): GrpcChannelCall;
  unary(
    method: string,
    request?: BinaryPayload,
    timeoutMs?: number | bigint
  ): GrpcUnaryResult;
  close(): void;
}

export class ProtoWriter {
  constructor();
  readonly freed: boolean;
  reserve(extra: number | bigint): this;
  writeVarint(value: number | bigint): this;
  writeKey(fieldNumber: number, wireType: number): this;
  writeRaw32(value: number): this;
  writeRaw64(value: number | bigint): this;
  writeUint64(fieldNumber: number, value: number | bigint): this;
  writeInt64(fieldNumber: number, value: number | bigint): this;
  writeBool(fieldNumber: number, value: boolean): this;
  writeFixed32(fieldNumber: number, value: number): this;
  writeFixed64(fieldNumber: number, value: number | bigint): this;
  writeFloat(fieldNumber: number, value: number): this;
  writeDouble(fieldNumber: number, value: number): this;
  writeBytes(fieldNumber: number, data: BinaryPayload): this;
  writeString(fieldNumber: number, value: string): this;
  toBuffer(): Buffer;
  free(): void;
}

export class ProtoReader {
  constructor(data: BinaryPayload);
  readonly closed: boolean;
  readVarint(): bigint | null;
  readField(): ProtoField | null;
  skipField(field: Pick<ProtoField, 'number' | 'wireType' | 'len'>): boolean;
  close(): void;
}

export class WebRtcConnection {
  private constructor();
  send(channelId: number, data: BinaryPayload, type?: number): number;
  bufferedAmount(): number;
  retain(): void;
  release(): void;
  close(): void;
}

export class WebRtcContext {
  constructor(port?: number);
  readonly freed: boolean;
  port(): number;
  fingerprint(): string | null;
  connectionCount(): number;
  setMessageHandler(
    handler:
      | ((conn: WebRtcConnection, channelId: number, data: Buffer, type: number) => void)
      | null
      | undefined
  ): void;
  setChannelHandler(
    handler:
      | ((conn: WebRtcConnection, channelId: number, label: string) => void)
      | null
      | undefined
  ): void;
  setCloseHandler(handler: ((conn: WebRtcConnection) => void) | null | undefined): void;
  handleOffer(sdpOffer: string): string;
  free(): void;
}

export class LiveMsg {
  constructor(options?: LiveMsgOptions);
  readonly destroyed: boolean;
  webrtcOffer(offerSdp: string): string;
  destroy(): void;
}

/* HTTP/3, WebTransport, DB Pools, Pub/Sub & Sync (src/http3.c) */
export interface Http3RequestOptions {
  headers?: Record<string, string | number | boolean | null | undefined> | Array<[string, string]>;
  body?: BinaryPayload | null;
}

export interface Http3Response {
  status: number;
  headers: Record<string, string | string[]>;
  rawHeaders: string[];
  body: Buffer;
}

export interface Http3DatagramStats {
  enqueued: number;
  dequeued: number;
  droppedFull: number;
  droppedAlloc: number;
  queueDepth: number;
}

export interface MultipartPartMeta {
  name: string;
  filename: string | null;
  contentType: string | null;
}

export interface MultipartStreamCallbacks {
  onPartBegin?: ((meta: MultipartPartMeta) => boolean | void) | null;
  onPartData?: ((chunk: Buffer) => boolean | void) | null;
  onPartEnd?: (() => boolean | void) | null;
}

export interface MultipartStreamOptions {
  maxHeaderBytes?: number;
  maxParts?: number;
}

export interface SchemaFieldDescriptor {
  type: SchemaType | number;
  name: string;
  required?: boolean;
  aliases?: string[];
}

export type SqlParam = string | number | boolean | null | undefined;

export class WebTransportClientStream {
  private constructor();
  readonly closed: boolean;
  read(maxBytes?: number): Buffer | null;
  write(data: BinaryPayload): number;
  flush(): number;
  close(): number;
}

export class WebTransportClientSession {
  private constructor();
  readonly closed: boolean;
  isOpen(): boolean;
  openBidi(): WebTransportClientStream | null;
  openUni(): WebTransportClientStream | null;
  sendDatagram(data: BinaryPayload): number;
  close(code?: number | bigint, reason?: string): number;
}

export class Http3Client {
  constructor();
  readonly closed: boolean;
  setServer(host: string, port: number): number;
  setCaBundle(caPath?: string | null): number;
  setInsecure(enabled: boolean): this;
  setTimeout(timeoutMs: number): this;
  setConnTimeout(timeoutMs: number): this;
  enable0Rtt(enabled: boolean): this;
  enableDatagrams(enabled: boolean, checked?: boolean): this;
  enableDatagramChannel(enabled: boolean, checked?: boolean): number;
  setMaxRetries(maxRetries: number): this;
  setRetryDelay(delayMs: number): this;
  request(method: string, path: string, options?: Http3RequestOptions): Http3Response;
  get(path: string, options?: Http3RequestOptions): Http3Response;
  post(path: string, body?: BinaryPayload | null, options?: Http3RequestOptions): Http3Response;
  sendDatagram(data: BinaryPayload): number;
  recvDatagram(maxBytes?: number): Buffer | null;
  getDatagramStats(): Http3DatagramStats;
  poll(timeoutMs?: number): number;
  connectWebTransport(path: string, origin?: string | null): WebTransportClientSession;
  close(): void;
}

export class PgPooledConn {
  private constructor();
  readonly released: boolean;
  exec(sql: string): void;
  query(sql: string, params?: SqlParam[]): unknown;
  release(): void;
}

export class PgPool {
  constructor(conninfo: string, size?: number);
  readonly closed: boolean;
  acquire(): PgPooledConn | null;
  release(conn: PgPooledConn): void;
  exec(sql: string): void;
  query(sql: string, params?: SqlParam[]): unknown;
  destroy(): void;
}

export class MySqlPooledConn {
  private constructor();
  readonly released: boolean;
  exec(sql: string): void;
  query(sql: string, params?: SqlParam[]): unknown;
  release(): void;
}

export class MySqlPool {
  constructor(conninfo: string, size?: number);
  readonly closed: boolean;
  acquire(): MySqlPooledConn | null;
  release(conn: MySqlPooledConn): void;
  exec(sql: string): void;
  query(sql: string, params?: SqlParam[]): unknown;
  destroy(): void;
}

export class RedisPubClient {
  constructor(host: string, port?: number);
  readonly closed: boolean;
  expire(key: string, seconds: number): void;
  publish(channel: string, message: string): void;
  close(): void;
}

export class RedisPubPool {
  constructor(host: string, port?: number, maxConns?: number);
  readonly closed: boolean;
  publish(channel: string, message: string): void;
  destroy(): void;
}

export class RedisSubscriber {
  private constructor();
  static subscribe(
    host: string,
    port: number,
    channels: string[],
    onMessage: (channel: string, message: string) => void,
    onClose?: (reason: string) => void
  ): RedisSubscriber;
  static psubscribe(
    host: string,
    port: number,
    patterns: string[],
    onMessage: (channel: string, message: string) => void,
    onClose?: (reason: string) => void
  ): RedisSubscriber;
  readonly closed: boolean;
  stop(): void;
}

export class NatsSubClient {
  constructor(url: string);
  readonly closed: boolean;
  subscribe(subject: string, onMessage: (subject: string, payload: string) => void): void;
  unsubscribe(): void;
  publishString(subject: string, data: string): void;
  dispatch(): void;
  close(): void;
}

export class MultipartStream {
  constructor(
    contentType: string,
    callbacks?: MultipartStreamCallbacks,
    options?: MultipartStreamOptions
  );
  readonly closed: boolean;
  feed(chunk: BinaryPayload): number;
  finish(): number;
  destroy(): void;
}

export class MemoryDb {
  constructor(image: Buffer | Uint8Array, readonly?: boolean);
  readonly closed: boolean;
  exec(sql: string): void;
  serialize(): Buffer;
  insertHealed(
    table: string,
    jsonStr: string,
    schema?: SchemaFieldDescriptor[] | null,
    threshold?: number
  ): void;
  queryStrict(sql: string, schema?: SchemaFieldDescriptor[] | null): unknown;
  close(): void;
}

export function cryptOpenLegacy(key: Buffer | Uint8Array, blob: Buffer | Uint8Array): Buffer;
export function transferSqliteToSocket(path?: string): number;

export const dbSync: {
  serve(memDb: MemoryDb, key: Buffer | Uint8Array, port?: number): number;
  pull(host: string, port: number, key: Buffer | Uint8Array): Buffer;
};

export const rdbms: {
  providerName(provider: number): string;
  probePort(port: number): number;
};

/* Core utilities, builders, ORM, scheduler, test client & BDR (src/core_extra.c) */
export type HttpMethodId = 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7;
export type OrmDialectId = 0 | 1 | 2 | 3 | 4 | 5;
export type LogLevelId = 0 | 1 | 2 | 3 | 4;

export type SchemaDefTuple =
  | [type: number, required: boolean, name: string, ...aliases: string[]];

export interface JsonSchemaAlignResult {
  modified: number;
  json: string;
  log: string;
}

export interface RgbColor {
  r: number;
  g: number;
  b: number;
}

export interface CssConfig {
  primaryColor?: string | RgbColor;
  secondaryColor?: string | RgbColor;
  roundnessPx?: number;
  spacingBasePx?: number;
  isDarkMode?: boolean;
}

export interface CssConfigDefaults {
  primaryColor: RgbColor;
  secondaryColor: RgbColor;
  roundnessPx: number;
  spacingBasePx: number;
  isDarkMode: boolean;
}

export interface ExtraCookieOptions {
  path?: string | null;
  domain?: string | null;
  sameSite?: string | null;
  maxAge?: number;
  httpOnly?: boolean;
  secure?: boolean;
}

export interface SchedulerStats {
  executed: number;
  cancelled: number;
}

export interface TestClientRouteOptions {
  name?: string | null;
  status?: number;
  body?: BinaryPayload;
  contentType?: string | null;
}

export interface TestClientRequestOptions {
  body?: BinaryPayload;
  contentType?: string | null;
  queryString?: string | null;
  headers?: Array<[string, string]> | Record<string, string> | null;
  cookies?: Array<[string, string]> | Record<string, string> | null;
}

export interface TestClientResponse {
  status: number;
  body: string;
  headers: Record<string, string>;
}

export type OrmCellValue = bigint | number | string | Buffer | null;

export interface OrmTypedResult {
  columns: string[];
  rows: OrmCellValue[][];
}

export interface ZodValidationError {
  field: string;
  message: string;
}

export interface ZodValidationResult {
  valid: boolean;
  errors: ZodValidationError[];
}

export interface ParsedSeqChunk {
  seq: number;
  total: number;
  payloadLen: number;
  chunkSize: number;
  payload: Buffer;
}

export class SString {
  constructor(handle?: unknown);
  static init(): SString;
  static initEscaped(): SString;
  readonly handle: unknown;
  assign(text: string): boolean;
  assignLen(data: BinaryPayload): boolean;
  append(text: string): boolean;
  appendLen(data: BinaryPayload): boolean;
  appendEscaped(text: string): boolean;
  appendSstring(other: SString | unknown): boolean;
  appendSstringEscaped(other: SString | unknown): boolean;
  borrow(data: BinaryPayload): boolean;
  adoptLen(data: BinaryPayload): boolean;
  adoptRegion(data: BinaryPayload, offset: number, len: number): boolean;
  ltrim(): boolean;
  rtrim(): boolean;
  trim(): boolean;
  changeSize(size: number, blowData?: boolean): boolean;
  seek(location: number): string | null;
  copy(): string;
  copyFrom(other: SString | unknown): boolean;
  compare(text: string): number;
  compareSstring(other: SString | unknown): number;
  getSize(): number;
  substr(start: number, length: number): SString | null;
  toString(): string;
  destroy(): void;
}

export const sstring: {
  create(): SString;
  init(): SString;
  initEscaped(): SString;
  SString: typeof SString;
};

export class JsonBuilder {
  constructor();
  beginObject(key?: string | null): this;
  endObject(): this;
  beginArray(key?: string | null): this;
  endArray(): this;
  addString(key: string | null, value: string): this;
  addInt(key: string | null, value: number): this;
  addBool(key: string | null, value: boolean): this;
  addNull(key?: string | null): this;
  addInt64(key: string | null, value: number | bigint): boolean;
  addUint64(key: string | null, value: number | bigint): boolean;
  addDouble(key: string | null, value: number): boolean;
  addRaw(key: string | null, rawJson: string): boolean;
  getRaw(): string | null;
  destroy(): void;
}

export const jsonExtra: {
  createBuilder(): JsonBuilder;
  schemaAlign(jsonInput: string | object, schemaDefs: SchemaDefTuple[]): JsonSchemaAlignResult;
  JsonBuilder: typeof JsonBuilder;
};

export class HtmlElement {
  constructor(tagOrHandle: string | unknown, isRawHandle?: boolean);
  readonly handle: unknown;
  addAttr(key: string, value: string | number | boolean): this;
  setId(id: string): this;
  addClass(className: string): this;
  setText(text: string | number | boolean): this;
  addChild(child: HtmlElement | unknown): this;
  render(): string;
  destroy(): void;
}

export class HtmlComponent {
  constructor(name: string);
  name(): string;
  instantiate(props?: object, children?: Array<HtmlElement | unknown>): HtmlElement;
  destroy(): void;
}

export const html: {
  element(tag: string): HtmlElement;
  component(name: string): HtmlComponent;
  HtmlElement: typeof HtmlElement;
  HtmlComponent: typeof HtmlComponent;
};

export class CssScope {
  constructor(componentName?: string | null);
  className(baseClass: string): string | null;
  addRule(baseClass: string, declarations: string): number;
  generateStylesheet(): string | null;
  destroy(): void;
}

export const css: {
  configDefaults(): CssConfigDefaults;
  generateVariables(config?: CssConfig | null): string | null;
  generateUtilityClasses(config?: CssConfig | null): string | null;
  generateStylesheet(config?: CssConfig | null): string | null;
  bundle(parts: string[], minify?: boolean): string | null;
  scope(componentName?: string): CssScope;
  CssScope: typeof CssScope;
};

export const cookieExtra: {
  encode(value: string): string | null;
  decode(encoded: string): string | null;
  get(header: string, name: string): string | null;
  set(name: string, value: string, options?: ExtraCookieOptions | null): string | null;
  delete(name: string): string | null;
};

export class QueryMap {
  constructor(handle?: unknown);
  static createInArena(generationBytes?: number): QueryMap;
  parse(raw: string): this;
  clear(): this;
  get(key: string): string | null;
  getAll(key: string): string[];
  set(key: string, value: string | number | boolean): this;
  delete(key: string): this;
  destroy(): void;
}

export const queryMap: {
  create(): QueryMap;
  createInArena(generationBytes?: number): QueryMap;
  QueryMap: typeof QueryMap;
};

export class Scheduler {
  constructor(workerCount?: number, queueCapacity?: number);
  submit(): boolean;
  schedule(delayMs: number): boolean;
  pendingCount(): number;
  cancelPending(): number;
  stats(): SchedulerStats;
  destroy(): void;
}

export const scheduler: {
  create(workerCount?: number, queueCapacity?: number): Scheduler;
  p2cSelectWorker(workerLoads: number[]): number;
  Scheduler: typeof Scheduler;
};

export class TestClient {
  constructor();
  addRoute(
    method: Method | HttpMethodId | 'CONNECT',
    routePath: string,
    options?: TestClientRouteOptions
  ): void;
  get(routePath: string): TestClientResponse | null;
  post(routePath: string, body?: string | null): TestClientResponse | null;
  postJson(routePath: string, body: string | object): TestClientResponse | null;
  put(routePath: string, body?: string | null): TestClientResponse | null;
  delete(routePath: string): TestClientResponse | null;
  patch(routePath: string, body?: string | null): TestClientResponse | null;
  request(
    method: Method | HttpMethodId | 'CONNECT',
    routePath: string,
    options?: TestClientRequestOptions | null
  ): TestClientResponse | null;
  postMultipart(
    routePath: string,
    fieldName: string,
    fileName: string,
    contentType: string,
    data: BinaryPayload
  ): TestClientResponse | null;
  setCookie(name: string, value: string, cookiePath?: string | null): this;
  getCookie(name: string): string | null;
  clearCookies(): this;
  annotateOpenApi(
    method: string,
    routePath: string,
    summary?: string | null,
    tags?: string | null
  ): this;
  urlFor(name: string, params?: Record<string, string> | null): string | null;
  destroy(): void;
}

export const testClient: {
  METHODS: Readonly<{
    GET: 0;
    POST: 1;
    PUT: 2;
    DELETE: 3;
    PATCH: 4;
    HEAD: 5;
    OPTIONS: 6;
    CONNECT: 7;
  }>;
  create(): TestClient;
  TestClient: typeof TestClient;
};

export class BdrCache {
  constructor();
  put(method: string, reqPath: string, data: BinaryPayload): this;
  putFixed(method: string, reqPath: string, data: BinaryPayload): this;
  putRevalidatable(method: string, reqPath: string, data: BinaryPayload): this;
  get(method: string, reqPath: string): Buffer | null;
  copyGet(method: string, reqPath: string): Buffer | null;
  getPinned(method: string, reqPath: string): Buffer | null;
  getPinnedCursor(method: string, reqPath: string): Buffer | null;
  setLimits(maxBytes?: number, maxEntryAgeSec?: number, revalidateHits?: number): this;
  destroy(): void;
}

export const bdr: {
  create(): BdrCache;
  BdrCache: typeof BdrCache;
};

export const compress: {
  registerBuiltin(name: string): boolean;
  unregisterAll(): void;
  availableBackends(): string[];
};

export class Arena {
  constructor(generationBytes?: number);
  alloc(size: number): bigint | null;
  owns(address: number | bigint): boolean;
  destroy(): void;
}

export const arena: {
  create(generationBytes?: number): Arena;
  Arena: typeof Arena;
};

export class Orm {
  private constructor();
  static openSqlite(dbPath?: string): Orm;
  static openSocket(fd: number): Orm;
  static socketpairCloexec(): [number, number];
  static immediateCommit(enable: boolean): void;
  useDialect(dialect: OrmDialectId | 'SQLITE' | 'POSTGRES' | 'MYSQL' | 'MARIADB' | 'ORACLE' | 'MSSQL'): this;
  commit(): boolean;
  rollback(): boolean;
  exec(sql: string): boolean;
  query(sql: string): unknown;
  queryTyped(sql: string): OrmTypedResult | null;
  insert(table: string, data: string | object): boolean;
  update(table: string, data: string | object, where?: string | null): boolean;
  delete(table: string, where?: string | null): boolean;
  select(table: string, columns?: string, where?: string | null): unknown;
  insertReturningInt(table: string, data: string | object, col: string): number | null;
  insertReturningLong(table: string, data: string | object, col: string): bigint | null;
  insertReturningLlong(table: string, data: string | object, col: string): bigint | null;
  insertReturningI64(table: string, data: string | object, col: string): bigint | null;
  insertReturningJson(table: string, data: string | object, col: string): unknown;
  selectOneInt(table: string, col: string, where?: string | null): number | null;
  selectOneLong(table: string, col: string, where?: string | null): bigint | null;
  selectOneLlong(table: string, col: string, where?: string | null): bigint | null;
  selectOneI64(table: string, col: string, where?: string | null): bigint | null;
  selectOneDouble(table: string, col: string, where?: string | null): number | null;
  selectOneString(table: string, col: string, where?: string | null): string | null;
  selectOneJson(table: string, col: string, where?: string | null): unknown;
  close(): void;
}

export const orm: {
  DIALECTS: Readonly<{
    SQLITE: 0;
    POSTGRES: 1;
    MYSQL: 2;
    MARIADB: 3;
    ORACLE: 4;
    MSSQL: 5;
  }>;
  openSqlite(dbPath?: string): Orm;
  openSocket(fd: number): Orm;
  socketpairCloexec(): [number, number];
  immediateCommit(enable: boolean): void;
  Orm: typeof Orm;
};

export const otel: {
  setHeader(name: string, value?: string | null): boolean;
};

export const zod: {
  validate(
    jsonInput: string | object,
    schemaDefs: SchemaDefTuple[],
    printErrors?: boolean
  ): ZodValidationResult;
  printErrors(errors: ZodValidationError[]): void;
};

export const templateExtra: {
  render(source: string, data?: string | object): string | null;
  renderFile(filePath: string, data?: string | object): string | null;
};

export const jwtExtra: {
  verify(token: string, secret: string): Record<string, unknown> | null;
  verifyEs256(token: string, key: string): Record<string, unknown> | null;
  verifyEd25519(token: string, key: string): Record<string, unknown> | null;
  claimGet(token: string, secret: string, key: string): string | null;
  splitChunks(token: string, chunkPayloadSize: number): Buffer[] | null;
  signChunks(
    payload: string | object,
    secret: string,
    expSeconds: number,
    chunkPayloadSize: number
  ): Buffer[] | null;
  joinChunks(chunks: Buffer[]): string | null;
  verifyChunks(chunks: Buffer[], secret: string): Record<string, unknown> | null;
};

export const nukeExtra: {
  sync(): number;
  serialize(): Buffer | null;
  deserialize(buffer: Buffer): number;
};

export const log: {
  LEVELS: Readonly<{
    NONE: 0;
    DEBUG: 1;
    INFO: 2;
    WARN: 3;
    ERROR: 4;
  }>;
  init(): void;
  write(level: LogLevelId | number, message: string | number | boolean): void;
  debug(name: string, message: string | number | boolean): void;
  info(name: string, message: string | number | boolean): void;
  warn(name: string, message: string | number | boolean): void;
  error(name: string, message: string | number | boolean): void;
};

export const shutdownExtra: {
  installHandlers(): void;
  restoreHandlers(): void;
};

export const runtime: {
  applyProfile(): void;
  tcpCorkEnabled(): boolean;
  getClientIpFromFd(fd: number): string | null;
};

export class FlashStore {
  constructor();
  set(key: string, value: string | number | boolean): this;
  get(key: string): string | null;
  peek(key: string): string | null;
  popAll(): Record<string, string> | null;
  destroy(): void;
}

export const flash: {
  create(): FlashStore;
  FlashStore: typeof FlashStore;
};

export class SeqAssembler {
  constructor(maxDataLen?: number);
  feed(chunkBuffer: Buffer): boolean;
  isComplete(): boolean;
  recoveryTargets(): number[];
  getData(): Buffer | null;
  reset(): this;
  destroy(): void;
}

export const seq: {
  buildHeader(seqNum: number, total: number, payloadLen: number, chunkSize: number): Buffer;
  parseChunk(buffer: Buffer): ParsedSeqChunk | null;
  createAssembler(maxDataLen?: number): SeqAssembler;
  SeqAssembler: typeof SeqAssembler;
};

/* Server, TLS, HTTP/2 flow control, HTTP/3 context, mux, middleware & reactor (src/server_extra.c) */
export type ServerHttpMethodInput =
  | Method
  | 'CONNECT'
  | 'UNKNOWN'
  | 0
  | 1
  | 2
  | 3
  | 4
  | 5
  | 6
  | 7
  | 8;

export interface HtmlElementSpec {
  tag: string;
  id?: string | null;
  className?: string | null;
  text?: string | null;
  attrs?: Record<string, string> | null;
  children?: HtmlElementSpec[] | null;
}

export interface BindFieldSpec {
  key: string;
  type: 'bool' | 'int' | 'uint' | 'float' | 'double' | 'string';
  required?: boolean;
  email?: boolean;
  minLen?: number;
  maxLen?: number;
  minVal?: number;
  maxVal?: number;
  regex?: string | null;
}

export interface BindResult {
  ok: boolean;
  data: Record<string, unknown> | null;
  errors: FieldError[];
}

export interface ExtraHttpRequestInfo {
  method: number;
  path: string | null;
  query: string | null;
  version: string | null;
  body: Buffer;
}

export interface HttpsContextOptions {
  enableHttp2?: boolean;
  enableHttp3?: boolean;
  app?: ExtraApp | null;
}

export interface TlsMetrics {
  handshakesTotal: number;
  handshakesResumedTotal: number;
  handshakesTls12Total: number;
  handshakesTls13Total: number;
  ciphersAes128GcmTotal: number;
  ciphersAes256GcmTotal: number;
  ciphersChacha20Total: number;
  ciphersOtherTotal: number;
  connectionsActive: number;
}

export interface Http2FlowControlState {
  receiveWindow: number;
  targetWindow: number;
  minWindow: number;
  maxWindow: number;
  pendingUpdate: number;
  sendWindow: number;
  srttUs: number;
  rttvarUs: number;
  networkQuality: number;
}

export interface Http2StreamFlowControlState {
  streamId: number;
  receiveWindow: number;
  targetWindow: number;
  minWindow: number;
  maxWindow: number;
  pendingUpdate: number;
  sendWindow: number;
}

export interface Http3CloseError {
  appError: boolean;
  code: bigint;
  reason: string | null;
}

export interface HealthzProbeResult {
  name: string | null;
  status: number;
  message: string | null;
}

export interface HealthzRunResult {
  overall: number;
  probes: HealthzProbeResult[];
}

export interface HealthzCheckKindResult {
  ok: boolean;
  json: string | null;
}

export interface CorsConfigOptions {
  origins?: string[];
  allowCredentials?: boolean;
  methods?: string | null;
  headers?: string | null;
  maxAgeSeconds?: number;
}

export interface OtelTraceOptions {
  endpoint?: string | null;
  serviceName?: string | null;
  queueCap?: number | bigint;
  batchSize?: number | bigint;
}

export interface RateLimitIpRedisOptions {
  requestsPerMinute?: number;
  keyPrefix?: string | null;
  timeoutMs?: number;
  failClosed?: boolean;
}

export interface MuxRouteInfo {
  method: number;
  path: string | null;
  isParametric: boolean;
  isWildcard: boolean;
}

export interface MuxStaticRouteOptions {
  status?: number;
  contentType?: string | null;
  body?: BinaryPayload;
}

export interface ReactorStats {
  running: boolean;
  eventCount: number;
  postCount: number;
  lastFd: number;
}

export interface StreamDispatchResult {
  status: number;
  data: Buffer;
}

export interface BoundSocket {
  fd: number;
  port: number;
}

export interface BdrConfigOptions {
  maxBytes?: number | bigint;
  maxEntryAgeSec?: number;
  revalidateHits?: number | bigint;
}

export interface OpenApiMetaOptions {
  title?: string | null;
  version?: string | null;
  description?: string | null;
  serverUrl?: string | null;
}

export interface MultiportDescriptor {
  valid: boolean;
  count: number;
  ports: number[];
}

export class HttpRequest {
  private constructor();
  static create(): HttpRequest;
  static parse(raw: string): HttpRequest | null;
  static parseLen(buf: BinaryPayload): HttpRequest | null;
  info(): ExtraHttpRequestInfo;
  addHeader(key: string, value: string): boolean;
  removeHeader(key: string): number;
  header(name: string): string | null;
  queryParam(name: string): string | null;
  pathParam(name: string): string | null;
  app(): ExtraApp | null;
  db(): unknown;
  clientIp(): string | null;
  wantsFragment(): boolean;
  fragmentTarget(): string | null;
  setStreamPriority(priority: number): boolean;
  bindJson(schema: BindFieldSpec[]): BindResult;
  bindForm(schema: BindFieldSpec[]): BindResult;
  bindQuery(schema: BindFieldSpec[]): BindResult;
  bindJsonOr400(res: HttpResponse, schema: BindFieldSpec[]): BindResult;
  bindQueryOr400(res: HttpResponse, schema: BindFieldSpec[]): BindResult;
  jwtClaims(): Record<string, unknown> | null;
  otelTraceId(): string | null;
  destroy(): void;
}

export class HttpResponse {
  private constructor();
  static create(): HttpResponse;
  static createInArena(generationBytes?: number): HttpResponse;
  readonly status: number;
  setStatus(status: number): void;
  addHeader(key: string, value: string): boolean;
  removeHeader(key: string): number;
  header(name: string): string | null;
  setBody(data: BinaryPayload): boolean;
  body(): Buffer;
  setBodyPtr(data: BinaryPayload): void;
  setBodyPtrManaged(data: BinaryPayload): void;
  setAltSvc(value: string | null): void;
  addSecurityHeaders(): void;
  addHsts(): void;
  setHtml(element: HtmlElementSpec, document?: boolean): boolean;
  setView(req: HttpRequest, content: HtmlElementSpec, layoutTag?: string | null): boolean;
  addOob(req: HttpRequest, element: HtmlElementSpec): boolean;
  htmlRedirect(req: HttpRequest, location: string): boolean;
  sendFile(filePath: string, contentTypeHint?: string | null): number;
  serialize(): Buffer;
  serializeHeaders(): string;
  stringify(): string;
  streamBegin(): boolean;
  streamWrite(chunk: BinaryPayload): boolean;
  streamEnd(): boolean;
  serveMetrics(): void;
  serveHealthz(): void;
  destroy(): void;
}

export const httpExtra: {
  METHODS: Readonly<{
    GET: 0;
    POST: 1;
    PUT: 2;
    DELETE: 3;
    PATCH: 4;
    HEAD: 5;
    OPTIONS: 6;
    CONNECT: 7;
    UNKNOWN: 8;
  }>;
  HttpRequest: typeof HttpRequest;
  HttpResponse: typeof HttpResponse;
  formatDate(epochSeconds: number): string;
  parseDate(dateStr: string): number;
  stringToMethodLen(method: string): number;
  parseRequest(raw: string): HttpRequest | null;
  parseRequestLen(buf: BinaryPayload): HttpRequest | null;
  createRequest(): HttpRequest;
  createResponse(): HttpResponse;
  createResponseInArena(generationBytes?: number): HttpResponse;
  continuationShedCount(): number;
  inflightCount(): number;
};

export class HttpsContext {
  private constructor();
  static init(certPath: string, keyPath: string): HttpsContext;
  static initWithOptions(
    certPath: string,
    keyPath: string,
    options?: HttpsContextOptions
  ): HttpsContext;
  reload(certPath: string, keyPath: string, app?: ExtraApp | null): boolean;
  addSniCert(hostname: string, certPath: string, keyPath: string): boolean;
  setClientCa(caFile: string, requireClientCert?: boolean): boolean;
  setOcspResponse(der?: BinaryPayload | null): boolean;
  setTicketRotationSec(intervalSec: number | bigint): boolean;
  rotateTicketKey(): boolean;
  destroy(): void;
}

export const httpsExtra: {
  HttpsContext: typeof HttpsContext;
  initContext(certPath: string, keyPath: string): HttpsContext;
  initContextWithOptions(
    certPath: string,
    keyPath: string,
    options?: HttpsContextOptions
  ): HttpsContext;
  idleTimeoutMs(): number;
  pendingHandshakes(): number;
  tlsMetrics(): TlsMetrics;
};

export class Http2StreamFlowControl {
  constructor(streamId: number, initialWindow: number, maxWindow: number);
  state(): Http2StreamFlowControlState;
  receive(bytes: number): boolean;
  consume(bytes: number): void;
  maybeWindowUpdate(connFc: Http2FlowControl, nowUs?: number | bigint, force?: boolean): Buffer;
  addSendWindow(increment: number): void;
  addSendWindowChecked(increment: number): boolean;
  adjustSendWindow(delta: number): void;
}

export class Http2FlowControl {
  constructor(initialWindow: number, maxWindow: number);
  state(): Http2FlowControlState;
  updateRtt(rttSampleUs: number | bigint): void;
  receive(bytes: number): boolean;
  consume(bytes: number): void;
  maybeWindowUpdate(nowUs?: number | bigint, force?: boolean): Buffer;
  addSendWindow(increment: number): void;
  addSendWindowChecked(increment: number): boolean;
  pacingAllowance(
    streamFc: Http2StreamFlowControl | null | undefined,
    requested: number | bigint,
    nowUs?: number | bigint
  ): number;
  reserveSend(streamFc: Http2StreamFlowControl, bytes: number, nowUs?: number | bigint): boolean;
}

export const http2FlowControl: {
  Http2FlowControl: typeof Http2FlowControl;
  Http2StreamFlowControl: typeof Http2StreamFlowControl;
  create(initialWindow: number, maxWindow: number): Http2FlowControl;
  createStream(
    streamId: number,
    initialWindow: number,
    maxWindow: number
  ): Http2StreamFlowControl;
};

export class Http3Context {
  private constructor();
  static init(certPath: string, keyPath: string): Http3Context;
  static initEphemeral(): Http3Context;
  reload(certPath: string, keyPath: string): boolean;
  lastCloseError(): Http3CloseError | null;
  setDatagramEnabled(enabled: boolean): void;
  setEarlyData(enabled: boolean): void;
  setPushEnabled(enabled: boolean): void;
  setHandshakeTimeout(ms: number): void;
  setIdleTimeout(ms: number): void;
  setNoprogressTimeout(ms: number): void;
  setPingPeriod(ms: number): void;
  destroy(): void;
}

export const http3Extra: {
  Http3Context: typeof Http3Context;
  initContext(certPath: string, keyPath: string): Http3Context;
  initContextEphemeral(): Http3Context;
};

export const healthzExtra: {
  STATUS: Readonly<{
    OK: 0;
    DEGRADED: 1;
    FAIL: 2;
  }>;
  KIND: Readonly<{
    LIVENESS: 1;
    READINESS: 2;
    ALL: 3;
  }>;
  registerEx(name: string, status: number, message?: string | null): boolean;
  addProbeEx(name: string, status: number, flags?: number): boolean;
  run(): HealthzRunResult;
  checkKind(kind?: number): HealthzCheckKindResult;
};

export const metricsExtra: {
  observeLd(id: number, value: number): void;
  setLd(id: number, value: number): void;
  serveHttp(res: HttpResponse): void;
};

export class ServerMiddleware {
  private constructor();
}

export const middleware: {
  LOG_FORMAT: Readonly<{
    COMMON: 0;
    COMBINED: 1;
    JSON: 2;
  }>;
  Middleware: typeof ServerMiddleware;
  accessLog(format?: number): ServerMiddleware | null;
  compress(minBodySize?: number | bigint): ServerMiddleware | null;
  compressEx(minBodySize?: number | bigint): ServerMiddleware | null;
  cors(): ServerMiddleware | null;
  corsAllowOrigin(origin: string): ServerMiddleware | null;
  corsConfig(options?: CorsConfigOptions): ServerMiddleware | null;
  csrf(app: ExtraApp): ServerMiddleware | null;
  jwtAuth(secret: string): ServerMiddleware | null;
  jwtGetClaims(req: HttpRequest): Record<string, unknown> | null;
  metrics(): ServerMiddleware | null;
  otelGetTraceId(req: HttpRequest): string | null;
  otelTrace(options?: OtelTraceOptions): ServerMiddleware | null;
  rateLimitIpRedis(app: ExtraApp, options?: RateLimitIpRedisOptions): ServerMiddleware | null;
  rateLimitReset(): void;
  requestId(headerName?: string | null): ServerMiddleware | null;
  session(app: ExtraApp): ServerMiddleware | null;
  wafLite(): ServerMiddleware | null;
};

export class MuxRoute {
  private constructor();
  info(): MuxRouteInfo;
  use(mw: ServerMiddleware): void;
}

export class MuxGroup {
  private constructor();
  handle(method: ServerHttpMethodInput, path: string, handlerName?: string): void;
  handleStatic(
    method: ServerHttpMethodInput,
    path: string,
    options?: MuxStaticRouteOptions
  ): boolean;
  destroy(): void;
}

export class MuxRouter {
  constructor();
  handle(method: ServerHttpMethodInput, path: string, handlerName?: string): void;
  handleStatic(
    method: ServerHttpMethodInput,
    path: string,
    options?: MuxStaticRouteOptions
  ): boolean;
  findRoute(method: ServerHttpMethodInput, path: string): MuxRoute | null;
  group(prefix: string): MuxGroup;
  serve(req: HttpRequest, res: HttpResponse): boolean;
  destroy(): void;
}

export const mux: {
  MuxRouter: typeof MuxRouter;
  MuxGroup: typeof MuxGroup;
  MuxRoute: typeof MuxRoute;
  createRouter(): MuxRouter;
};

export class ReactorTimer {
  constructor();
  arm(reactor: Reactor, delayUs: number | bigint): boolean;
  cancel(reactor: Reactor): void;
  isArmed(): boolean;
  firedCount(): number;
}

export class Reactor {
  constructor();
  ignoreGlobalShutdown(): void;
  start(): boolean;
  stop(): void;
  add(fd: number): boolean;
  addOut(fd: number): boolean;
  mod(fd: number): boolean;
  del(fd: number): boolean;
  post(): boolean;
  stats(): ReactorStats;
  destroy(): void;
}

export const reactor: {
  Reactor: typeof Reactor;
  ReactorTimer: typeof ReactorTimer;
  create(): Reactor;
  createTimer(): ReactorTimer;
};

export class IoQueue {
  constructor(capacity?: number | bigint);
  start(): boolean;
  stop(): void;
  submit(): boolean;
  completedCount(): number;
  destroy(): void;
}

export const ioQueue: {
  IoQueue: typeof IoQueue;
  create(capacity?: number | bigint): IoQueue;
};

export class ConnToken {
  private constructor();
  adopt(): boolean;
  untrack(): boolean;
  isClosed(): boolean;
}

export const connRegistry: {
  ConnToken: typeof ConnToken;
  track(): ConnToken;
  flush(): void;
  sweepAll(): void;
  pendingCount(): number;
};

export class StreamRequest {
  constructor(head: BinaryPayload);
  feed(chunk: BinaryPayload): boolean;
  end(): boolean;
  dispatch(app: ExtraApp): StreamDispatchResult;
  destroy(): void;
}

export const streamReq: {
  StreamRequest: typeof StreamRequest;
  begin(head: BinaryPayload): StreamRequest;
};

export const sockets: {
  makeIpv4(address: string, port?: number, backlog?: number): BoundSocket;
  makeDual(address: string, port?: number, backlog?: number): BoundSocket;
};

export class ExtraApp {
  private constructor();
  static create(): ExtraApp;
  use(mw: ServerMiddleware): boolean;
  setAssetPrefix(prefix: string): boolean;
  addAsset(name: string, data: BinaryPayload, contentType?: string | null): boolean;
  addAssetFile(name: string, filePath: string, contentType?: string | null): boolean;
  assetUrl(name: string): string | null;
  autoRdbms(port: number): boolean;
  configureBdr(options?: BdrConfigOptions): void;
  enableMetrics(): void;
  enableOpenapi(jsonPath?: string | null, meta?: OpenApiMetaOptions): void;
  enableSwagger(mountPath: string, openapiJsonPath: string): void;
  getDb(): unknown;
  getDbPool(): unknown;
  getRedisPool(): unknown;
  getScheduler(): unknown;
  enableGrpcHealth(): boolean;
  setGrpcHealthStatus(service: string, serving: boolean): boolean;
  grpcHealthWatchers(): number;
  enableGrpcReflection(): boolean;
  unregisterGrpc(service: string, method: string): boolean;
  http3Context(): Http3Context | null;
  setMaxMemspace(size: number | bigint): void;
  setTlsGroups(groups?: string | null): void;
  useDb(dbPath: string): boolean;
  useDbPool(dbPath: string, maxConns?: number | bigint): boolean;
  useEch(echKeyPath: string, echDirPath: string): boolean;
  useHttp3(enabled: boolean): boolean;
  useHttps3(enabled: boolean): boolean;
  useNukeDb(dbPath: string, syncIntervalMs?: number): boolean;
  usePqcLayer(enabled: boolean): void;
  useRedis(host: string, port: number, maxConns?: number | bigint): boolean;
  useScheduler(workerCount?: number | bigint, queueCapacity?: number | bigint): boolean;
  wsAllowOrigins(path: string, origins?: string[] | null): boolean;
  wsSetDeflate(path: string, enabled: boolean): boolean;
  multiportGetApp(port: number): ExtraApp | null;
  destroy(): void;
}

export const appExtra: {
  ExtraApp: typeof ExtraApp;
  create(): ExtraApp;
};

export const multiport: {
  createFromArray(ports: number[]): MultiportDescriptor;
};

/* Server-side realtime, gRPC, WebTransport, SSE & RDBMS mount (src/app_realtime.c, lib/app_realtime.js) */
export interface RealtimeSyncWs {
  readonly request: unknown;
  send(opcode: number, data: Buffer | string | Uint8Array): number;
  receive(): { fin: boolean; opcode: number; payload: Buffer } | null;
  close(code?: number, reason?: string | null): number;
  done(): void;
}
export interface RealtimeAsyncWs {
  readonly request: unknown;
  send(opcode: number, data: Buffer | string | Uint8Array): number;
  close(code?: number, reason?: string | null): number;
}
export interface RealtimeSseStream {
  readonly request: unknown;
  send(event: string | null, data: string, id?: string | null, retryMs?: number): void;
  comment(text: string): void;
  write(raw: string | Buffer): void;
  close(): void;
}
export interface RealtimeGrpcStream {
  readonly request: unknown;
  recv(): Buffer | null;
  send(payload: Buffer | string | Uint8Array): number;
  close(status?: number, message?: string | null): number;
  cancelled(): boolean;
  deadlineRemainingMs(): number;
  setRetryPushback(delayMs: number): void;
}
export interface RealtimeWtStream {
  read(maxBytes?: number): Buffer | null;
  write(data: Buffer | string | Uint8Array): number;
  flush(): void;
  close(): void;
}
export interface RealtimeWtSession {
  openBidiStream(): RealtimeWtStream;
  openUniStream(): RealtimeWtStream;
  sendDatagram(data: Buffer | string | Uint8Array): number;
  maxDatagramSize(): number;
  close(errorCode?: number, reason?: string | null): void;
}
export class RealtimeApp {
  constructor(handle?: unknown);
  readonly handle: unknown;
  rdbmsMountRuntime(provider: number, port: number): boolean;
  dispatchMemory(rawRequest: Buffer | string | Uint8Array): Buffer;
  setErrorHandler(handler: ((req: unknown, status: number, reply: (body: Buffer | string, status?: number, contentType?: string | null) => void) => unknown) | null): this;
  mountGraphqlWs(path: string, endpoint: GraphqlWsEndpoint): this;
  ws(path: string, handler: (conn: RealtimeSyncWs, req: unknown) => unknown, opts?: number): this;
  wsAsync(path: string, handlers: {
    onOpen?: (conn: RealtimeAsyncWs, req: unknown) => void;
    onMessage: (conn: RealtimeAsyncWs, frame: { fin: boolean; opcode: number; payload: Buffer }) => void;
    onClose?: (conn: RealtimeAsyncWs) => void;
  }): this;
  sse(path: string, handler: (req: unknown, stream: RealtimeSseStream) => unknown): this;
  grpcUnary(service: string, method: string, handler: (req: unknown, msg: Buffer, reply: (payload: Buffer | string | null, status?: number, message?: string | null) => void) => unknown): number;
  grpcStream(service: string, method: string, handler: (req: unknown, stream: RealtimeGrpcStream) => unknown): number;
  cloneGrpcRoutesFrom(srcApp: RealtimeApp | unknown): number;
  destroyGrpcRoutes(): void;
  useWebTransport(handler: ((req: unknown, session: RealtimeWtSession, reply: (status?: number) => void) => unknown) | null): this;
  setWebTransportNewStreamHandler(handler: ((stream: RealtimeWtStream) => void) | null): this;
}
export const appRealtime: {
  readonly RDBMS_PROVIDER: Readonly<{ NONE: 0; POSTGRES: 1; MYSQL: 2; MARIADB: 3; ORACLE: 4; MSSQL: 5 }>;
  readonly ENDPOINT_OPTS: Readonly<{ DYNAMIC: number; FIXED: number; FILE: number; PUBLIC_FIXED: number; DEFAULT: number }>;
  readonly WS_OPCODE: Readonly<{ CONTINUATION: 0; TEXT: 1; BINARY: 2; CLOSE: 8; PING: 9; PONG: 10 }>;
  readonly GRPC_STATUS: Readonly<Record<string, number>>;
  readonly SyncWebSocketConnection: new (...args: unknown[]) => RealtimeSyncWs;
  readonly AsyncWebSocketConnection: new (...args: unknown[]) => RealtimeAsyncWs;
  readonly SseStream: new (...args: unknown[]) => RealtimeSseStream;
  readonly GrpcServerStream: new (...args: unknown[]) => RealtimeGrpcStream;
  readonly WebTransportSession: new (...args: unknown[]) => RealtimeWtSession;
  readonly WebTransportStream: new (...args: unknown[]) => RealtimeWtStream;
  readonly RealtimeApp: typeof RealtimeApp;
  rdbmsMountRuntime(app: unknown, provider: number, port: number): boolean;
  dispatchMemory(app: unknown, rawRequest: Buffer | string | Uint8Array): Buffer;
  setErrorHandler(app: unknown, handler: ((req: unknown, status: number, reply: (body: Buffer | string, status?: number, contentType?: string | null) => void) => unknown) | null): void;
  mountGraphqlWs(app: unknown, path: string, endpoint: GraphqlWsEndpoint): void;
  addWsRoute(app: unknown, path: string, handler: (conn: RealtimeSyncWs, req: unknown) => unknown, opts?: number): void;
  addWsAsyncRoute(app: unknown, path: string, handlers: {
    onOpen?: (conn: RealtimeAsyncWs, req: unknown) => void;
    onMessage: (conn: RealtimeAsyncWs, frame: { fin: boolean; opcode: number; payload: Buffer }) => void;
    onClose?: (conn: RealtimeAsyncWs) => void;
  }): void;
  addSseRoute(app: unknown, path: string, handler: (req: unknown, stream: RealtimeSseStream) => unknown): void;
  addGrpcUnary(app: unknown, service: string, method: string, handler: (req: unknown, msg: Buffer, reply: (payload: Buffer | string | null, status?: number, message?: string | null) => void) => unknown): number;
  addGrpcStream(app: unknown, service: string, method: string, handler: (req: unknown, stream: RealtimeGrpcStream) => unknown): number;
  cloneGrpcRoutes(dstApp: unknown, srcApp: unknown): number;
  destroyGrpcRoutes(app: unknown): void;
  useWebTransport(app: unknown, handler: ((req: unknown, session: RealtimeWtSession, reply: (status?: number) => void) => unknown) | null): void;
  setWebTransportNewStreamHandler(app: unknown, handler: ((stream: RealtimeWtStream) => void) | null): void;
};
