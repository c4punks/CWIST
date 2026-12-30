/// <reference types="node" />

/** One HTTP request. A copy: it stays valid after the response was sent. */
export class Request {
  private constructor();
  readonly method: string;
  readonly path: string;
  /** For example "HTTP/1.1". */
  readonly httpVersion: string;
  /** Values of the `:name` segments of the route. */
  readonly params: Record<string, string>;
  /** Raw body; empty when the request has none. */
  readonly body: Buffer;
  readonly query: URLSearchParams;
  /** Headers by lower-case name. Repeated ones are joined with ", " ("; " for Cookie). */
  readonly headers: Record<string, string | undefined>;
  /** Header `name` in any case. */
  get(name: string): string | undefined;
  /** Body as UTF-8 text. */
  text(): string;
  /** Body parsed as JSON. Throws SyntaxError when it is not JSON. */
  json(): unknown;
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

/** A handler that throws, or whose promise rejects, answers 500. */
export type Handler = (req: Request, res: Response) => unknown;

export type Method = 'GET' | 'POST' | 'PUT' | 'DELETE' | 'PATCH' | 'HEAD' | 'OPTIONS';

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
   * Starts the server on `port` (0 picks a free one). Resolves with the port
   * once connections are accepted; rejects when the port cannot be bound.
   */
  listen(port: number): Promise<number>;
  /**
   * Stops accepting connections, waits for open requests (up to
   * CWIST_DRAIN_TIMEOUT seconds) and resolves when the server has stopped.
   */
  close(): Promise<void>;
  /** Resolves when the server has stopped, by close(), SIGTERM or SIGINT. */
  readonly closed: Promise<void>;
}

/** Creates an App. */
export function createApp(): App;
