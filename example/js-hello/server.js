#!/usr/bin/env node
// CWIST hello world in JavaScript. Build bindings/js first (see its README),
// then run `node example/js-hello/server.js` and
// curl http://127.0.0.1:8080/ and curl http://127.0.0.1:8080/users/42.
'use strict';

const { createApp } = require('../../bindings/js');

const app = createApp();
app.use((req, res, next) => {
  res.set('X-Powered-By', 'CWIST JS');
  next();
});
app.get('/', (req, res) => res.send('Hello, World!'));
app.get('/users/:id', (req, res) => res.send(`user ${req.params.id}`));

// PORT overrides the default 8080.
app.listen(Number(process.env.PORT ?? 8080)).then((port) => {
  console.log(`Listening on http://127.0.0.1:${port} (press Ctrl-C to stop)`);
});
