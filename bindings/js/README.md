# CWIST for JavaScript

JavaScript bindings for CWIST, built on Node-API. HTTP parsing, routing and
socket I/O run in C on CWIST's threads; handlers are ordinary JavaScript
functions and run on the JavaScript thread. The binding is experimental: it
covers routes, middleware, static files, requests, responses and the server,
and its API may change.

```js
const { createApp } = require('cwist');

const app = createApp();
app.use((req, res, next) => {
  res.set('X-Powered-By', 'CWIST');
  next();
});
app.get('/', (req, res) => res.send('Hello, World!'));
app.get('/users/:id', async (req, res) => {
  const user = await findUser(req.params.id);
  if (!user) return res.status(404).json({ error: 'no such user' });
  res.json(user);
});
app.post('/echo', (req, res) => res.json(req.json()));

app.listen(8080).then((port) => console.log(`listening on port ${port}`));
```

## Requirements

- Node.js 22 or newer on Linux or macOS, and what `node-gyp` needs to build
  an addon (Python 3, make, a C compiler).
- CWIST 4.7 or newer installed with `make install` and found by `pkg-config`.
  Its bundled libraries must be position-independent, which they are when the
  Makefile sets `CMAKE_POSITION_INDEPENDENT_CODE`. Otherwise the linker stops
  with "recompile with -fPIC".

```sh
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cd bindings/js && npm install && npm test
```

## API

`index.d.ts` has the types.

| Object | Members |
|---|---|
| `App` (`createApp()`) | `get`, `post`, `put`, `delete`, `patch`, `route(method, path, handler)`, `use(middleware)`, `onError(handler)`, `onStatus(status, handler)`, `static(prefix, directory, options)`, `listen(port)`, `close()`, `closed` |
| `Request` | `method`, `path`, `httpVersion`, `params`, `query` (`URLSearchParams`), `headers`, `get(name)`, `body` (`Buffer`), `text()`, `json()` |
| `Response` | `status(code)`, `set(name, value)`, `append(name, value)`, `get(name)`, `send(body)`, `json(value)`, `sent`, `statusCode` |

- A handler may answer at once, after an `await`, or from a callback. When it
  throws or its promise rejects, the client gets 500 and the error is written
  to stderr. `onError` replaces that answer.
- Middleware runs in JavaScript, for requests that reach a JavaScript handler.
  Static files, and a 404 or 405 without an `onStatus` handler, are answered by
  CWIST and skip it.
- A handler that never answers leaves its request open. When the garbage
  collector frees the `Response`, CWIST answers 500.
- CWIST writes `Content-Length`, `Transfer-Encoding` and `Connection` itself,
  so `set` refuses them.

## Server behaviour

- One server per process: CWIST keeps the listening socket and the shutdown
  flag per process. A second `listen` rejects until the first server stopped.
  The server runs in one process; it does not fork workers.
- The server listens on all interfaces.
- While it runs, SIGTERM and SIGINT stop it gracefully, and handlers added with
  `process.on` for these signals are not called. `app.closed` resolves when the
  server has stopped, and the earlier handlers are back in place.
- `close()` waits for open requests, at most `CWIST_DRAIN_TIMEOUT` seconds
  (default 5). CWIST closes idle keep-alive connections in a periodic sweep, so
  one of them can delay `close()` by a few seconds.
- At most 65536 requests wait for the JavaScript thread; more are answered with
  503.
