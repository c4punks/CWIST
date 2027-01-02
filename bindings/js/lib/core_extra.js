'use strict';

const native = require('./native');

const HTTP_METHODS = Object.freeze({
  GET: 0,
  POST: 1,
  PUT: 2,
  DELETE: 3,
  PATCH: 4,
  HEAD: 5,
  OPTIONS: 6,
  CONNECT: 7,
});

const ORM_DIALECTS = Object.freeze({
  SQLITE: 0,
  POSTGRES: 1,
  MYSQL: 2,
  MARIADB: 3,
  ORACLE: 4,
  MSSQL: 5,
});

const MACRO_LOG_LEVELS = Object.freeze({
  NONE: 0,
  DEBUG: 1,
  INFO: 2,
  WARN: 3,
  ERROR: 4,
});

function checkText(value, label) {
  if (typeof value !== 'string') throw new TypeError(`${label} must be a string`);
  if (value.includes('\0')) throw new TypeError(`${label} must not contain a NUL character`);
  return value;
}

function checkOptionalText(value, label) {
  if (value === null || value === undefined) return null;
  return checkText(value, label);
}

function checkSize(value, label) {
  if (typeof value !== 'number' || !Number.isSafeInteger(value) || value < 0) {
    throw new RangeError(`${label} must be a non-negative safe integer`);
  }
  return value;
}

function resolveMethod(method) {
  if (typeof method === 'number') {
    if (!Number.isInteger(method) || method < 0 || method > 7) {
      throw new RangeError('HTTP method must be between 0 and 7');
    }
    return method;
  }
  const key = String(method).toUpperCase();
  const val = HTTP_METHODS[key];
  if (val === undefined) throw new TypeError(`unknown HTTP method: ${method}`);
  return val;
}

function resolveDialect(dialect) {
  if (typeof dialect === 'number') {
    if (!Number.isInteger(dialect) || dialect < 0 || dialect > 5) {
      throw new RangeError('ORM dialect must be between 0 and 5');
    }
    return dialect;
  }
  const key = String(dialect).toUpperCase();
  const val = ORM_DIALECTS[key];
  if (val === undefined) throw new TypeError(`unknown ORM dialect: ${dialect}`);
  return val;
}

function toJsonString(value, label) {
  return typeof value === 'string' ? checkText(value, label) : JSON.stringify(value);
}

/* --- SString -------------------------------------------------------------- */

class SString {
  #handle;

  constructor(handle) {
    this.#handle = handle ?? native.sstringCreate();
  }

  static init() {
    return new SString(native.sstringInit());
  }

  static initEscaped() {
    return new SString(native.sstringInitEscaped());
  }

  get handle() {
    return this.#handle;
  }

  assign(text) {
    return native.sstringAssign(this.#handle, checkText(text, 'text'));
  }

  assignLen(data) {
    return native.sstringAssignLen(this.#handle, data);
  }

  append(text) {
    return native.sstringAppend(this.#handle, checkText(text, 'text'));
  }

  appendLen(data) {
    return native.sstringAppendLen(this.#handle, data);
  }

  appendEscaped(text) {
    return native.sstringAppendEscaped(this.#handle, checkText(text, 'text'));
  }

  appendSstring(other) {
    return native.sstringAppendSstring(this.#handle, other instanceof SString ? other.handle : other);
  }

  appendSstringEscaped(other) {
    return native.sstringAppendSstringEscaped(
      this.#handle,
      other instanceof SString ? other.handle : other
    );
  }

  borrow(data) {
    return native.sstringBorrow(this.#handle, data);
  }

  adoptLen(data) {
    return native.sstringAdoptLen(this.#handle, data);
  }

  adoptRegion(data, offset, len) {
    return native.sstringAdoptRegion(
      this.#handle,
      data,
      checkSize(offset, 'offset'),
      checkSize(len, 'len'),
    );
  }

  ltrim() {
    return native.sstringLtrim(this.#handle);
  }

  rtrim() {
    return native.sstringRtrim(this.#handle);
  }

  trim() {
    return native.sstringTrim(this.#handle);
  }

  changeSize(size, blowData = false) {
    return native.sstringChangeSize(this.#handle, checkSize(size, 'size'), Boolean(blowData));
  }

  seek(location) {
    return native.sstringSeek(this.#handle, checkSize(location, 'location'));
  }

  copy() {
    return native.sstringCopy(this.#handle);
  }

  copyFrom(other) {
    return native.sstringCopySstring(this.#handle, other instanceof SString ? other.handle : other);
  }

  compare(text) {
    return native.sstringCompare(this.#handle, checkText(text, 'text'));
  }

  compareSstring(other) {
    return native.sstringCompareSstring(
      this.#handle,
      other instanceof SString ? other.handle : other
    );
  }

  getSize() {
    return native.sstringGetSize(this.#handle);
  }

  substr(start, length) {
    const h = native.sstringSubstr(this.#handle, start, length);
    return h ? new SString(h) : null;
  }

  toString() {
    return native.sstringToString(this.#handle);
  }

  destroy() {
    native.sstringDestroy(this.#handle);
  }
}

const sstring = {
  create() {
    return new SString();
  },
  init() {
    return SString.init();
  },
  initEscaped() {
    return SString.initEscaped();
  },
  SString,
};

/* --- JsonBuilder & schema align ------------------------------------------- */

class JsonBuilder {
  #handle;

  constructor() {
    this.#handle = native.jsonBuilderCreate();
  }

  beginObject(key = null) {
    if (key === null || key === undefined) {
      native.jsonBeginObject(this.#handle);
    } else {
      native.jsonBeginObjectKey(this.#handle, checkText(key, 'key'));
    }
    return this;
  }

  endObject() {
    native.jsonEndObject(this.#handle);
    return this;
  }

  beginArray(key = null) {
    native.jsonBeginArray(this.#handle, checkOptionalText(key, 'key'));
    return this;
  }

  endArray() {
    native.jsonEndArray(this.#handle);
    return this;
  }

  addString(key, value) {
    native.jsonAddString(this.#handle, checkOptionalText(key, 'key'), checkText(value, 'value'));
    return this;
  }

  addInt(key, value) {
    native.jsonAddInt(this.#handle, checkOptionalText(key, 'key'), value);
    return this;
  }

  addBool(key, value) {
    native.jsonAddBool(this.#handle, checkOptionalText(key, 'key'), Boolean(value));
    return this;
  }

  addNull(key = null) {
    native.jsonAddNull(this.#handle, checkOptionalText(key, 'key'));
    return this;
  }

  addInt64(key, value) {
    return native.jsonAddInt64(this.#handle, checkOptionalText(key, 'key'), value);
  }

  addUint64(key, value) {
    return native.jsonAddUint64(this.#handle, checkOptionalText(key, 'key'), value);
  }

  addDouble(key, value) {
    return native.jsonAddDouble(this.#handle, checkOptionalText(key, 'key'), value);
  }

  addRaw(key, rawJson) {
    return native.jsonAddRaw(
      this.#handle,
      checkOptionalText(key, 'key'),
      checkText(rawJson, 'rawJson')
    );
  }

  getRaw() {
    return native.jsonGetRaw(this.#handle);
  }

  destroy() {
    native.jsonBuilderDestroy(this.#handle);
  }
}

const jsonExtra = {
  createBuilder() {
    return new JsonBuilder();
  },
  schemaAlign(jsonInput, schemaDefs) {
    return native.jsonSchemaAlign(toJsonString(jsonInput, 'jsonInput'), schemaDefs);
  },
  JsonBuilder,
};

/* --- HTML ----------------------------------------------------------------- */

class HtmlElement {
  #handle;

  constructor(tagOrHandle, isRawHandle = false) {
    this.#handle = isRawHandle ? tagOrHandle : native.htmlElementCreate(checkText(tagOrHandle, 'tag'));
  }

  get handle() {
    return this.#handle;
  }

  addAttr(key, value) {
    native.htmlElementAddAttr(this.#handle, checkText(key, 'key'), checkText(String(value), 'value'));
    return this;
  }

  setId(id) {
    native.htmlElementSetId(this.#handle, checkText(id, 'id'));
    return this;
  }

  addClass(className) {
    native.htmlElementAddClass(this.#handle, checkText(className, 'className'));
    return this;
  }

  setText(text) {
    native.htmlElementSetText(this.#handle, checkText(String(text), 'text'));
    return this;
  }

  addChild(child) {
    native.htmlElementAddChild(this.#handle, child instanceof HtmlElement ? child.handle : child);
    return this;
  }

  render() {
    return native.htmlRender(this.#handle);
  }

  destroy() {
    native.htmlElementDestroy(this.#handle);
  }
}

class HtmlComponent {
  #handle;

  constructor(name) {
    this.#handle = native.htmlComponentCreate(checkText(name, 'name'));
  }

  name() {
    return native.htmlComponentName(this.#handle);
  }

  instantiate(props = {}, children = []) {
    const handles = children.map((c) => (c instanceof HtmlElement ? c.handle : c));
    return new HtmlElement(native.htmlComponentInstantiate(this.#handle, props, handles), true);
  }

  destroy() {
    native.htmlComponentDestroy(this.#handle);
  }
}

const html = {
  element(tag) {
    return new HtmlElement(tag);
  },
  component(name) {
    return new HtmlComponent(name);
  },
  HtmlElement,
  HtmlComponent,
};

/* --- CSS ------------------------------------------------------------------ */

class CssScope {
  #handle;

  constructor(componentName = '') {
    this.#handle = native.cssScopeInit(checkOptionalText(componentName, 'componentName'));
  }

  className(baseClass) {
    return native.cssScopeClass(this.#handle, checkText(baseClass, 'baseClass'));
  }

  addRule(baseClass, declarations) {
    return native.cssScopeAddRule(
      this.#handle,
      checkText(baseClass, 'baseClass'),
      checkText(declarations, 'declarations')
    );
  }

  generateStylesheet() {
    return native.cssScopeGenerateStylesheet(this.#handle);
  }

  destroy() {
    native.cssScopeDestroy(this.#handle);
  }
}

const css = {
  configDefaults() {
    return native.cssConfigDefaults();
  },
  generateVariables(config = null) {
    return native.cssGenerateVariables(config);
  },
  generateUtilityClasses(config = null) {
    return native.cssGenerateUtilityClasses(config);
  },
  generateStylesheet(config = null) {
    return native.cssGenerateStylesheet(config);
  },
  bundle(parts, minify = false) {
    return native.cssBundle(parts, Boolean(minify));
  },
  scope(componentName = '') {
    return new CssScope(componentName);
  },
  CssScope,
};

/* --- Cookie extra --------------------------------------------------------- */

const cookieExtra = {
  encode(value) {
    return native.cookieEncode(checkText(value, 'value'));
  },
  decode(encoded) {
    return native.cookieDecode(checkText(encoded, 'encoded'));
  },
  get(header, name) {
    return native.cookieGet(checkText(header, 'header'), checkText(name, 'name'));
  },
  set(name, value, options = null) {
    return native.cookieSet(checkText(name, 'name'), checkText(value, 'value'), options);
  },
  delete(name) {
    return native.cookieDelete(checkText(name, 'name'));
  },
};

/* --- QueryMap ------------------------------------------------------------- */

class QueryMap {
  #handle;

  constructor(handle) {
    this.#handle = handle ?? native.queryMapCreate();
  }

  static createInArena(generationBytes = 0) {
    return new QueryMap(native.queryMapCreateInArena(generationBytes));
  }

  parse(raw) {
    native.queryMapParse(this.#handle, checkText(raw, 'raw'));
    return this;
  }

  clear() {
    native.queryMapClear(this.#handle);
    return this;
  }

  get(key) {
    return native.queryMapGet(this.#handle, checkText(key, 'key'));
  }

  getAll(key) {
    return native.queryMapGetAll(this.#handle, checkText(key, 'key'));
  }

  set(key, value) {
    native.queryMapSet(this.#handle, checkText(key, 'key'), checkText(String(value), 'value'));
    return this;
  }

  delete(key) {
    native.queryMapDelete(this.#handle, checkText(key, 'key'));
    return this;
  }

  destroy() {
    native.queryMapDestroy(this.#handle);
  }
}

const queryMap = {
  create() {
    return new QueryMap();
  },
  createInArena(generationBytes = 0) {
    return QueryMap.createInArena(generationBytes);
  },
  QueryMap,
};

/* --- Scheduler ------------------------------------------------------------ */

class Scheduler {
  #handle;

  constructor(workerCount = 1, queueCapacity = 0) {
    this.#handle = native.schedulerCreate(workerCount, queueCapacity);
  }

  submit() {
    return native.schedulerSubmit(this.#handle);
  }

  schedule(delayMs) {
    return native.schedulerSchedule(this.#handle, delayMs);
  }

  pendingCount() {
    return native.schedulerPendingCount(this.#handle);
  }

  cancelPending() {
    return native.schedulerCancelPending(this.#handle);
  }

  stats() {
    return native.schedulerStats(this.#handle);
  }

  destroy() {
    native.schedulerDestroy(this.#handle);
  }
}

const scheduler = {
  create(workerCount = 1, queueCapacity = 0) {
    return new Scheduler(workerCount, queueCapacity);
  },
  p2cSelectWorker(workerLoads) {
    return native.schedP2cSelectWorker(workerLoads);
  },
  Scheduler,
};

/* --- TestClient ----------------------------------------------------------- */

class TestClient {
  #handle;

  constructor() {
    this.#handle = native.testClientCreate();
  }

  addRoute(method, routePath, options = {}) {
    const {
      name = null,
      status = 200,
      body = '',
      contentType = 'text/plain',
    } = options;
    return native.testClientAddRoute(
      this.#handle,
      resolveMethod(method),
      checkText(routePath, 'path'),
      checkOptionalText(name, 'name'),
      status,
      body,
      checkOptionalText(contentType, 'contentType')
    );
  }

  get(routePath) {
    return native.testClientGet(this.#handle, checkText(routePath, 'path'));
  }

  post(routePath, body = null) {
    return native.testClientPost(
      this.#handle,
      checkText(routePath, 'path'),
      checkOptionalText(body, 'body')
    );
  }

  postJson(routePath, body) {
    return native.testClientPostJson(
      this.#handle,
      checkText(routePath, 'path'),
      toJsonString(body, 'body')
    );
  }

  put(routePath, body = null) {
    return native.testClientPut(
      this.#handle,
      checkText(routePath, 'path'),
      checkOptionalText(body, 'body')
    );
  }

  delete(routePath) {
    return native.testClientDelete(this.#handle, checkText(routePath, 'path'));
  }

  patch(routePath, body = null) {
    return native.testClientPatch(
      this.#handle,
      checkText(routePath, 'path'),
      checkOptionalText(body, 'body')
    );
  }

  request(method, routePath, options = null) {
    return native.testClientRequestEx(
      this.#handle,
      resolveMethod(method),
      checkText(routePath, 'path'),
      options
    );
  }

  postMultipart(routePath, fieldName, fileName, contentType, data) {
    return native.testClientPostMultipart(
      this.#handle,
      checkText(routePath, 'path'),
      checkText(fieldName, 'fieldName'),
      checkText(fileName, 'fileName'),
      checkText(contentType, 'contentType'),
      data
    );
  }

  setCookie(name, value, cookiePath = '/') {
    native.testClientSetCookie(
      this.#handle,
      checkText(name, 'name'),
      checkText(value, 'value'),
      checkOptionalText(cookiePath, 'path')
    );
    return this;
  }

  getCookie(name) {
    return native.testClientGetCookie(this.#handle, checkText(name, 'name'));
  }

  clearCookies() {
    native.testClientClearCookies(this.#handle);
    return this;
  }

  annotateOpenApi(method, routePath, summary = null, tags = null) {
    native.testClientOpenApiAnnotate(
      this.#handle,
      checkText(String(method), 'method'),
      checkText(routePath, 'path'),
      checkOptionalText(summary, 'summary'),
      checkOptionalText(tags, 'tags')
    );
    return this;
  }

  urlFor(name, params = null) {
    return native.testClientUrlFor(this.#handle, checkText(name, 'name'), params);
  }

  destroy() {
    native.testClientDestroy(this.#handle);
  }
}

const testClient = {
  METHODS: HTTP_METHODS,
  create() {
    return new TestClient();
  },
  TestClient,
};

/* --- BDR ------------------------------------------------------------------ */

class BdrCache {
  #handle;

  constructor() {
    this.#handle = native.bdrCreate();
  }

  put(method, reqPath, data) {
    native.bdrPut(this.#handle, checkText(method, 'method'), checkText(reqPath, 'path'), data);
    return this;
  }

  putFixed(method, reqPath, data) {
    native.bdrPutFixed(this.#handle, checkText(method, 'method'), checkText(reqPath, 'path'), data);
    return this;
  }

  putRevalidatable(method, reqPath, data) {
    native.bdrPutRevalidatable(
      this.#handle,
      checkText(method, 'method'),
      checkText(reqPath, 'path'),
      data
    );
    return this;
  }

  get(method, reqPath) {
    return native.bdrGet(this.#handle, checkText(method, 'method'), checkText(reqPath, 'path'));
  }

  copyGet(method, reqPath) {
    return native.bdrCopyGet(this.#handle, checkText(method, 'method'), checkText(reqPath, 'path'));
  }

  getPinned(method, reqPath) {
    return native.bdrGetPinned(
      this.#handle,
      checkText(method, 'method'),
      checkText(reqPath, 'path')
    );
  }

  getPinnedCursor(method, reqPath) {
    return native.bdrGetPinnedCursor(
      this.#handle,
      checkText(method, 'method'),
      checkText(reqPath, 'path')
    );
  }

  setLimits(maxBytes = 0, maxEntryAgeSec = 0, revalidateHits = 0) {
    native.bdrSetLimits(this.#handle, maxBytes, maxEntryAgeSec, revalidateHits);
    return this;
  }

  destroy() {
    native.bdrDestroy(this.#handle);
  }
}

const bdr = {
  create() {
    return new BdrCache();
  },
  BdrCache,
};

/* --- Compress ------------------------------------------------------------- */

const compress = {
  registerBuiltin(name) {
    return native.compressRegisterBuiltin(checkText(name, 'name'));
  },
  unregisterAll() {
    native.compressUnregisterAll();
  },
  availableBackends() {
    return native.compressAvailableBackends();
  },
};

/* --- Arena ---------------------------------------------------------------- */

class Arena {
  #handle;

  constructor(generationBytes = 0) {
    this.#handle = native.arenaCreate(checkSize(generationBytes, 'generationBytes'));
  }

  alloc(size) {
    return native.arenaAlloc(this.#handle, checkSize(size, 'size'));
  }

  owns(address) {
    return native.arenaOwns(this.#handle, address);
  }

  destroy() {
    native.arenaDestroy(this.#handle);
  }
}

const arena = {
  create(generationBytes = 0) {
    return new Arena(generationBytes);
  },
  Arena,
};

/* --- ORM ------------------------------------------------------------------ */

class Orm {
  #handle;

  constructor(handle) {
    this.#handle = handle;
  }

  static openSqlite(dbPath = ':memory:') {
    return new Orm(native.ormOpenSqlite(checkText(dbPath, 'path')));
  }

  static openSocket(fd) {
    return new Orm(native.ormOpenSocket(fd));
  }

  static socketpairCloexec() {
    return native.ormSocketpairCloexec();
  }

  static immediateCommit(enable) {
    native.ormImmediateCommit(Boolean(enable));
  }

  useDialect(dialect) {
    native.ormUseDialect(this.#handle, resolveDialect(dialect));
    return this;
  }

  commit() {
    return native.ormCommit(this.#handle);
  }

  rollback() {
    return native.ormRollback(this.#handle);
  }

  exec(sql) {
    return native.ormExec(this.#handle, checkText(sql, 'sql'));
  }

  query(sql) {
    const raw = native.ormQuery(this.#handle, checkText(sql, 'sql'));
    return raw === null ? null : JSON.parse(raw);
  }

  queryTyped(sql) {
    return native.ormQueryTyped(this.#handle, checkText(sql, 'sql'));
  }

  insert(table, data) {
    return native.ormInsert(this.#handle, checkText(table, 'table'), toJsonString(data, 'data'));
  }

  update(table, data, where = null) {
    return native.ormUpdate(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkOptionalText(where, 'where')
    );
  }

  delete(table, where = null) {
    return native.ormDelete(
      this.#handle,
      checkText(table, 'table'),
      checkOptionalText(where, 'where')
    );
  }

  select(table, columns = '*', where = null) {
    const raw = native.ormSelect(
      this.#handle,
      checkText(table, 'table'),
      checkText(columns, 'columns'),
      checkOptionalText(where, 'where')
    );
    return raw === null ? null : JSON.parse(raw);
  }

  insertReturningInt(table, data, col) {
    return native.ormInsertReturningInt(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkText(col, 'returningCol')
    );
  }

  insertReturningLong(table, data, col) {
    return native.ormInsertReturningLong(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkText(col, 'returningCol')
    );
  }

  insertReturningLlong(table, data, col) {
    return native.ormInsertReturningLlong(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkText(col, 'returningCol')
    );
  }

  insertReturningI64(table, data, col) {
    return native.ormInsertReturningI64(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkText(col, 'returningCol')
    );
  }

  insertReturningJson(table, data, col) {
    const raw = native.ormInsertReturningJson(
      this.#handle,
      checkText(table, 'table'),
      toJsonString(data, 'data'),
      checkText(col, 'returningCol')
    );
    return raw === null ? null : JSON.parse(raw);
  }

  selectOneInt(table, col, where = null) {
    return native.ormSelectOneInt(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneLong(table, col, where = null) {
    return native.ormSelectOneLong(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneLlong(table, col, where = null) {
    return native.ormSelectOneLlong(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneI64(table, col, where = null) {
    return native.ormSelectOneI64(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneDouble(table, col, where = null) {
    return native.ormSelectOneDouble(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneString(table, col, where = null) {
    return native.ormSelectOneString(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
  }

  selectOneJson(table, col, where = null) {
    const raw = native.ormSelectOneJson(
      this.#handle,
      checkText(table, 'table'),
      checkText(col, 'column'),
      checkOptionalText(where, 'where')
    );
    return raw === null ? null : JSON.parse(raw);
  }

  close() {
    native.ormClose(this.#handle);
  }
}

const orm = {
  DIALECTS: ORM_DIALECTS,
  openSqlite(dbPath = ':memory:') {
    return Orm.openSqlite(dbPath);
  },
  openSocket(fd) {
    return Orm.openSocket(fd);
  },
  socketpairCloexec() {
    return Orm.socketpairCloexec();
  },
  immediateCommit(enable) {
    Orm.immediateCommit(enable);
  },
  Orm,
};

/* --- OTEL, Zod, Template -------------------------------------------------- */

const otel = {
  setHeader(name, value = null) {
    return native.otelSetHeader(checkText(name, 'name'), checkOptionalText(value, 'value'));
  },
};

const zod = {
  validate(jsonInput, schemaDefs, printErrors = false) {
    return native.zodValidate(toJsonString(jsonInput, 'jsonInput'), schemaDefs, Boolean(printErrors));
  },
  printErrors(errors) {
    native.zodPrintErrors(errors);
  },
};

const templateExtra = {
  render(source, data = {}) {
    return native.templateRenderSimple(checkText(source, 'source'), toJsonString(data, 'data'));
  },
  renderFile(filePath, data = {}) {
    return native.templateRenderFileSimple(checkText(filePath, 'filePath'), toJsonString(data, 'data'));
  },
};

/* --- JWT extra ------------------------------------------------------------ */

const jwtExtra = {
  verify(token, secret) {
    const raw = native.jwtVerify(checkText(token, 'token'), checkText(secret, 'secret'));
    return raw === null ? null : JSON.parse(raw);
  },
  verifyEs256(token, key) {
    const raw = native.jwtVerifyEs256(checkText(token, 'token'), checkText(key, 'key'));
    return raw === null ? null : JSON.parse(raw);
  },
  verifyEd25519(token, key) {
    const raw = native.jwtVerifyEd25519(checkText(token, 'token'), checkText(key, 'key'));
    return raw === null ? null : JSON.parse(raw);
  },
  claimGet(token, secret, key) {
    return native.jwtClaimGet(
      checkText(token, 'token'),
      checkText(secret, 'secret'),
      checkText(key, 'key')
    );
  },
  splitChunks(token, chunkPayloadSize) {
    return native.jwtSplitChunks(checkText(token, 'token'), chunkPayloadSize);
  },
  signChunks(payload, secret, expSeconds, chunkPayloadSize) {
    return native.jwtSignChunks(
      toJsonString(payload, 'payload'),
      checkText(secret, 'secret'),
      expSeconds,
      chunkPayloadSize
    );
  },
  joinChunks(chunks) {
    return native.jwtJoinChunks(chunks);
  },
  verifyChunks(chunks, secret) {
    const raw = native.jwtVerifyChunks(chunks, checkText(secret, 'secret'));
    return raw === null ? null : JSON.parse(raw);
  },
};

/* --- NukeDB extra --------------------------------------------------------- */

const nukeExtra = {
  sync() {
    return native.nukeSync();
  },
  serialize() {
    return native.nukeSerialize();
  },
  deserialize(buffer) {
    if (!Buffer.isBuffer(buffer)) throw new TypeError('buffer must be a Buffer');
    return native.nukeDeserialize(buffer);
  },
};

/* --- Logging, shutdown, runtime helpers ----------------------------------- */

const log = {
  LEVELS: MACRO_LOG_LEVELS,
  init() {
    native.logInit();
  },
  write(level, message) {
    native.logWrite(level, checkText(String(message), 'message'));
  },
  debug(name, message) {
    native.loggerDebug(checkText(name, 'name'), checkText(String(message), 'message'));
  },
  info(name, message) {
    native.loggerInfo(checkText(name, 'name'), checkText(String(message), 'message'));
  },
  warn(name, message) {
    native.loggerWarn(checkText(name, 'name'), checkText(String(message), 'message'));
  },
  error(name, message) {
    native.loggerError(checkText(name, 'name'), checkText(String(message), 'message'));
  },
};

const shutdownExtra = {
  installHandlers() {
    native.shutdownInstallHandlers();
  },
  restoreHandlers() {
    native.shutdownRestoreHandlers();
  },
};

const runtime = {
  applyProfile() {
    native.applyProfile();
  },
  tcpCorkEnabled() {
    return native.tcpCorkEnabled();
  },
  getClientIpFromFd(fd) {
    return native.getClientIpFromFd(fd);
  },
};

/* --- Flash ---------------------------------------------------------------- */

class FlashStore {
  #handle;

  constructor() {
    this.#handle = native.flashStoreCreate();
  }

  set(key, value) {
    native.flashSet(this.#handle, checkText(key, 'key'), checkText(String(value), 'value'));
    return this;
  }

  get(key) {
    return native.flashGet(this.#handle, checkText(key, 'key'));
  }

  peek(key) {
    return native.flashPeek(this.#handle, checkText(key, 'key'));
  }

  popAll() {
    const raw = native.flashPopAllJson(this.#handle);
    return raw === null ? null : JSON.parse(raw);
  }

  destroy() {
    native.flashStoreDestroy(this.#handle);
  }
}

const flash = {
  create() {
    return new FlashStore();
  },
  FlashStore,
};

/* --- Seq ------------------------------------------------------------------ */

class SeqAssembler {
  #handle;

  constructor(maxDataLen = 0) {
    this.#handle =
      maxDataLen > 0 ? native.seqAssemblerCreateLimited(maxDataLen) : native.seqAssemblerCreate();
  }

  feed(chunkBuffer) {
    if (!Buffer.isBuffer(chunkBuffer)) throw new TypeError('chunkBuffer must be a Buffer');
    return native.seqAssemblerFeed(this.#handle, chunkBuffer);
  }

  isComplete() {
    return native.seqAssemblerIsComplete(this.#handle);
  }

  recoveryTargets() {
    return native.seqAssemblerRecoveryTargets(this.#handle);
  }

  getData() {
    return native.seqAssemblerGetData(this.#handle);
  }

  reset() {
    native.seqAssemblerReset(this.#handle);
    return this;
  }

  destroy() {
    native.seqAssemblerDestroy(this.#handle);
  }
}

const seq = {
  buildHeader(seqNum, total, payloadLen, chunkSize) {
    return native.seqChunkBuildHeader(seqNum, total, payloadLen, chunkSize);
  },
  parseChunk(buffer) {
    if (!Buffer.isBuffer(buffer)) throw new TypeError('buffer must be a Buffer');
    return native.seqChunkParse(buffer);
  },
  createAssembler(maxDataLen = 0) {
    return new SeqAssembler(maxDataLen);
  },
  SeqAssembler,
};

module.exports = {
  sstring,
  jsonExtra,
  html,
  css,
  cookieExtra,
  queryMap,
  scheduler,
  testClient,
  bdr,
  compress,
  arena,
  orm,
  otel,
  zod,
  templateExtra,
  jwtExtra,
  nukeExtra,
  log,
  shutdownExtra,
  runtime,
  flash,
  seq,
};
