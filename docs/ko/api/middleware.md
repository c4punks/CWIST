# 미들웨어 API

미들웨어를 쓰면 요청이 최종 핸들러에 도달하기 전에 가로채서 처리할 수 있습니다.

## 함수

### `cwist_app_use`
전역 미들웨어를 등록합니다. 미들웨어는 등록한 순서대로 실행됩니다.
```c
void cwist_app_use(cwist_app *app, cwist_middleware_func mw);
```

체인은 라우트, 에셋, 정적 파일에 대해 실행되고, 요청을 처리할 대상이 없을 때 CWIST가 보내는 400, 404, 405 응답에도 실행됩니다. 그래서 액세스 로그, 요청 ID, 메트릭, 속도 제한, CORS가 이런 응답도 처리합니다. 요청이 만들어지기 전에 HTTP 파서가 거부한 요청(잘못된 요청 줄이나 헤더, 잘못된 이스케이프가 든 쿼리 등)에는 체인을 실행하지 않고 응답합니다.

## 내장 미들웨어

### Request ID 미들웨어
요청마다 고유 ID를 만들어 요청과 응답 양쪽의 `X-Request-Id` 헤더에 넣습니다.
```c
#include <cwist/sys/app/middleware.h>
cwist_app_use(app, cwist_mw_request_id(NULL));
```

### 액세스 로그 미들웨어
요청 정보(메서드, 경로, 상태, 지연 시간)를 stdout에 기록합니다.
기록되는 크기는 응답 본문의 크기이며, 정적 파일과 포인터 본문도 포함합니다. `HEAD` 요청이나 `304` 응답처럼 본문을 보내지 않으면 0입니다.
`cwist_async_defer()`로 지연시킨 응답은 체인이 반환되는 시점에 상태와 크기를 알 수 없으므로 `-`로 기록합니다. JSON 형식에서는 `null`입니다.
```c
cwist_app_use(app, cwist_mw_access_log(CWIST_LOG_COMBINED));
```

#### 비동기 로그 출력

기본적으로 액세스 로그 줄과 `cwist_logger_*` 줄은 요청을 처리하는 스레드가 stdout이나 stderr에 직접 씁니다. 이때 블록 버퍼링 방식의 stdio를 쓰므로 줄이 하나씩 fd에 도달하지 않고 여러 줄이 한꺼번에 도달할 수 있습니다. 출력 대상이 TTY이면 줄 버퍼링을 유지합니다. 시작할 때 `cwist_log_async_start()`를 한 번 호출하면 백그라운드 스레드 하나가 대신 씁니다. 줄마다 즉시 전달되게 하려면 이 방법을 써야 합니다. 이렇게 하면 요청 스레드는 줄을 포맷해 버퍼에 복사하는 일만 합니다.

```c
#include <cwist/sys/app/logger.h>

cwist_log_async_start(0);   /* 0 = 스트림마다 256 KiB 버퍼 */
cwist_app_use(app, cwist_mw_access_log(CWIST_LOG_COMBINED));
cwist_app_listen(app, 8080);
cwist_log_async_stop();     /* 아직 큐에 남은 줄을 씁니다 */
```

- **줄:** 각 줄은 잘리지 않으며, 같은 스트림의 줄은 기록한 순서를 유지합니다.
- **버퍼가 가득 찼을 때:** 버퍼가 가득 차면 호출자가 빈 공간이 생길 때까지 기다립니다. 줄은 하나도 버리지 않습니다.
- **긴 줄:** 버퍼보다 큰 줄은 동기로 쓰므로 순서가 어긋날 수 있습니다.
- **종료:** `exit()` 시점에 큐에 남아 있는 줄은 `atexit` 훅이 씁니다. `_exit()`을 호출하기 전에는 `cwist_log_async_flush()`를 호출하세요.
- **워커:** fork된 워커(`CWIST_WORKERS`)는 각자 첫 줄을 쓸 때 자기 writer를 시작합니다.
- **섞어 쓰기:** 같은 스트림에 `printf`로 쓴 출력과 큐에 들어간 줄 사이의 순서는 보장하지 않습니다.
- **WASM:** 지원하지 않습니다. `cwist_log_async_start()`가 `false`를 반환하고 로깅은 동기 방식으로 남습니다.

### 속도 제한 미들웨어
IP 하나가 분당 보낼 수 있는 요청 수를 제한합니다. IP마다(IPv6는 /64 단위로 묶음) `requests_per_minute`개의 토큰을 담는 토큰 버킷이 있고, 이 버킷은 같은 속도로 계속 채워집니다. 그래서 클라이언트는 한도까지 한꺼번에 보낼 수 있고, 그 뒤로는 채워지는 속도만큼 보낼 수 있습니다. 한도를 넘으면 `Retry-After`와 함께 429로 응답합니다.
```c
cwist_app_use(app, cwist_mw_rate_limit_ip(60));
```
버킷은 서버 하나의 워커 프로세스(`CWIST_WORKERS`)가 함께 쓰는 공유 메모리에 있으므로, 한도는 워커마다가 아니라 서버 전체에 적용됩니다. 서로 다른 서버 프로세스나 호스트는 각자 버킷을 따로 둡니다. 추적하는 클라이언트는 최대 1024개이며, 이를 넘으면 가장 오래전에 본 클라이언트를 뺍니다.

### Redis 기반 공유 속도 제한

위의 로컬 리미터는 버킷을 서버 하나 안에 보관합니다. 서로 독립된 서버 프로세스가 한도 하나를
공유하려면 프로세스마다 **DB 0, 기본 사용자, AUTH 없음 조건의 전용 풀**을 따로 만들고, 같은
prefix와 한도를 쓰세요. 교체된 연결은 처음 상태에서 시작합니다. AUTH, SELECT, HELLO를 비롯한 연결
상태를 다시 적용하지 않습니다. 시간 제한 호출이 연결 하나를 폐기한 뒤에는, 이 풀을 함께 쓰는 기존
방식의 호출도 새 연결을 받을 수 있습니다. 한도가 키에 들어가므로, 한도가 다른 리미터는 prefix가
같아도 카운터를 따로 씁니다.

```c
cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", 6379, 4);
cwist_rate_limit_redis_cfg_t cfg = {
    .pool = pool,
    .requests_per_minute = 60,
    .key_prefix = "my-service:rate:",
    .timeout_ms = 50,
    .fail_closed = true,
};
cwist_middleware_func limit = cwist_mw_rate_limit_ip_redis(&cfg);
/* main 안에서: 등록에 실패하면 시작을 중단합니다. */
if (!pool || !limit) return 1;
cwist_app_use(app, limit);
/* 인스턴스마다 프로세스 하나: 살아 있는 풀을 fork하지 마세요. */
cwist_app_listen_ex(app, 8080, 1, -1);
cwist_redis_pool_destroy(pool);
```

각 키는 `prefix + limit + ":" + peer-IP` 형태입니다. IPv6 피어는 인메모리 리미터와 마찬가지로 /64
단위로 묶습니다. Lua EVAL 한 번으로 카운터를 올리고 첫 요청에서 60초 만료를 설정합니다. 만료가
빠져 있으면 복구하되, 진행 중인 윈도는 연장하지 않습니다. 윈도는 프로세스 로컬 시계의 경계가
아니라 첫 요청 시점에 시작합니다. 허용한 시도와 거부한 시도를 모두 셉니다. 한도를 넘으면 429로
응답하며, `Retry-After`에는 윈도에 남은 초를 올림해서 넣습니다.

`fail_closed = false`(기본값)이면 백엔드 오류가 나도 요청을 허용합니다. `true`이면 오류가 났을 때
429가 아니라 503을 반환합니다. 타임아웃, 풀 고갈, 잘못된 응답, 소켓 피어 누락이 모두 여기에
해당합니다. 실패한 명령은 절대 재시도하지 않습니다. 이미 카운터를 올렸을 수 있기 때문입니다. 로컬
폴백 카운터는 없습니다.

요청 시간 예산에는 풀 대기, 캐시된 피어로의 재연결, 쓰기, 응답 I/O가 포함됩니다. 0을 주면 50 ms가
되고 최댓값은 60000 ms입니다. 이 미들웨어는 블로킹 미들웨어이며 비동기 리액터 호출이 아닙니다.
스케줄링 지연까지 실시간으로 보장하지는 않습니다. 최초 풀 생성과 DNS는 이 예산에 들어가지 않습니다.
설정과 프로세스마다 첫 번째 백엔드 실패가 났을 때 오류 코드와 정책을 담은 경고를 stderr로 내보냅니다.
키와 자격 증명은 로그에 남기지 않습니다. Redis 명령 예산은 애플리케이션 로깅에 걸리는 시간을
제한하지 않습니다. 최초 풀 생성에 실패했거나 설정이 잘못되었으면 NULL을 반환합니다.

풀은 fork 이후에, 서빙하는 프로세스마다 따로 만드세요. 상속받은 풀은 시간 제한 API가 거부합니다.
모든 호출이 멈출 때까지 풀을 유지한 다음 파괴하세요. 자동으로 fork되는 `CWIST_WORKERS` 자식에 쓸
용도로 fork 이전에 만든 풀을 등록하면 안 됩니다. 이 API는 워커 시작 훅을 추가하지 않습니다.
프로세스 하나에는 서로 다른 불변 설정이 8개까지 들어가며, 같은 설정은 슬롯을 재사용합니다. prefix는
복사해서 보관하며 128바이트로 제한됩니다.

소켓 피어만 사용합니다. Forwarded 계열 헤더로는 키를 고를 수 없습니다. 연결된 TCP 피어 fd가 없는
요청(예: QUIC 요청)은 피어 누락 실패 정책을 따릅니다. 이 API는 QUIC 경로 메타데이터를 추출하지
않습니다. IPv6 키는 /64 prefix가 아니라 전체 주소(/128)를 쓰므로, IPv6 주소를 바꿔 가며 쓰는
클라이언트는 버킷을 따로 얻습니다. 리버스 프록시 뒤에서는 신뢰할 수 있는 업스트림이 클라이언트의
출발지 주소를 보존하지 않는 한 프록시 주소를 제한하게 됩니다. Redis RESP2는 평문이므로 루프백,
사설망, 별도의 TLS 터널 중 하나를 쓰세요. 기본 사용자의 ACL은 EVAL, INCR, PTTL, PEXPIRE를 허용해야
합니다. 서버가 AUTH를 요구하면 모든 호출이 실패하며, 그러면 설정한 실패 정책이 모든 요청에
적용됩니다. eviction, 페일오버, 외부에서의 삭제가 카운터를 초기화할 수 있습니다. Redis 데이터가
유실되는 상황까지 아우르는 전역 일관성 보장은 아닙니다.

redis-server를 설치한 상태에서 `make redis-rate-limit-e2e`를 실행하세요. 러너는 자체 루프백 Redis를
띄우며, 조용히 건너뛰는 일이 없습니다. C 프로세스 두 개가 각자 풀을 만들고 실제 TCP 피어 fd로
미들웨어를 호출합니다. 두 프로세스의 시도 40번이 허용 7번을 나눠 씁니다. 이 테스트는 TTL, 만료,
네임스페이스, 실패 정책도 검사합니다. 일반 유닛 테스트 타깃은 테스트 포트를 주지 않으면 실제
Redis를 쓰는 부분만 건너뜁니다.

### 세션 미들웨어
클라이언트별 데이터를 서명된 쿠키(HMAC-SHA256)에 보관합니다. `cwist_app_use_session()`은 서명 시크릿을 설정합니다. 미들웨어는 핸들러 실행 전에 세션을 `req->session`에 불러오고, 핸들러 실행 후 세션이 바뀌었으면 쿠키를 씁니다. 두 호출이 모두 필요합니다. 미들웨어가 없으면 `req->session`은 NULL로 남고 쿠키도 보내지 않습니다.
```c
#include <cwist/net/http/session.h>

cwist_app_use_session(app, getenv("SESSION_SECRET")); /* NULL: 시작할 때마다 무작위 */
cwist_app_use(app, cwist_mw_session(app));

/* 핸들러 안에서: */
const char *n = cwist_session_get(req->session, "visits");
char buf[16];
snprintf(buf, sizeof(buf), "%d", n ? atoi(n) + 1 : 1);
cwist_session_set(req->session, "visits", buf);
```
세션을 읽는 미들웨어보다 먼저 등록하세요. 데이터는 서명만 하고 암호화하지 않으므로 클라이언트가 읽을 수 있습니다. 비밀 정보는 서버 쪽에 두세요. 쿠키 이름의 기본값은 `cwist_session`(`cwist_app_set_session_name()`)이고 수명의 기본값은 하루(`cwist_app_set_session_max_age()`)입니다. `cwist_session_invalidate()`를 호출하면 쿠키를 지웁니다.

### CORS 미들웨어
교차 출처 접근은 기본적으로 꺼져 있습니다. 정확한 출처 하나를 명시적으로 허용하거나, 의도적으로 공개하는 리소스에만 `"*"`를 쓰세요. 조건에 맞는 `OPTIONS` 프리플라이트 요청은 `OPTIONS` 라우트가 없는 경로에서도 204 No Content를 반환하며, 허용하지 않은 출처는 CORS 헤더를 받지 못합니다.
```c
cwist_app_use(app, cwist_mw_cors_allow_origin("https://app.example.com"));
```
`cwist_mw_cors()`는 교차 출처를 허용하지 않는 호환용 진입점으로 남아 있습니다. 와일드카드 접근을 허용하려면 `cwist_mw_cors_allow_origin("*")`로 명시적으로 옵트인해야 합니다.

여러 출처, 자격 증명, 사용자 지정 메서드와 헤더, 프리플라이트 캐시 시간을 함께 설정하려면 `cwist_mw_cors_config()`를 사용하세요.
```c
cwist_middleware_func cwist_mw_cors_config(const char *const *allowed_origins, size_t origin_count,
                                           bool allow_credentials, const char *allowed_methods,
                                           const char *allowed_headers, int max_age_seconds);
```
`allowed_origins`에는 비어 있지 않은 출처 문자열이 하나 이상(`origin_count > 0`) 있어야 하며, 설정 문자열은 모두 복사됩니다(full-GC 모드에서는 소유권 해제 처리). `allow_credentials`가 `true`이면 `Access-Control-Allow-Credentials: true`를 내보내며 Fetch 명세에 따라 와일드카드 `"*"` 출처는 거부합니다. `allowed_methods`나 `allowed_headers`에 `NULL`을 넘기면 기본값을 쓰고, `max_age_seconds`가 음수이면 `86400`을 선택합니다. 설정이 잘못되었거나 슬롯이 모두 찼으면 `NULL`을 반환합니다.

### Prometheus 메트릭 미들웨어
Prometheus 노출 형식의 `/metrics` 엔드포인트를 제공합니다. 요청 수, 지연 시간 히스토그램, 활성 연결 수를 추적합니다. 레지스트리와 TLS, 파이프라이닝 카운터는 워커 프로세스(`CWIST_WORKERS`)가 함께 쓰는 공유 메모리에 있으므로, 어느 워커가 응답하든 모든 워커의 합계를 보여 줍니다.
```c
#include <cwist/sys/app/middleware.h>
cwist_app_use(app, cwist_mw_metrics());
```

엔드포인트가 읽는 레지스트리는 직접 갱신할 수도 있습니다(`cwist/sys/metrics/metrics.h`). `cwist_metric_set()`과 `cwist_metric_observe()`는 `long double`을 받는데, 이 타입은 C 밖에서 통용되는 표현이 없습니다. `cwist_metric_set_f64()`와 `cwist_metric_observe_f64()`는 `double`을 받으며 그 밖의 동작은 같습니다. 값은 `round(value * 1000)`으로 저장되고, NaN이나 무한대, 범위를 벗어난 값은 무시됩니다. 두 함수 모두 락 없이 동작하며 어느 스레드에서든 호출할 수 있습니다.
```c
void cwist_metric_set_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value);
void cwist_metric_observe_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value);

cwist_metric_set_f64(cwist_metrics_registry(), CWIST_METRIC_FLOW_WINDOW_HEALTH, 87.5);
```

### JWT 인증 미들웨어
`Authorization` 헤더의 `Bearer` 토큰을 HMAC-SHA256으로 검증합니다. 검증에 실패하면 `401 Unauthorized`로 응답하고 체인을 중단합니다. 디코딩한 클레임은 뒤따르는 핸들러에서 `cwist_mw_jwt_get_claims()`로 가져올 수 있습니다.
```c
cwist_app_use(app, cwist_mw_jwt_auth("my-secret"));

// 이 미들웨어 뒤에 있는 핸들러 안에서:
const cwist_jwt_claims *claims = cwist_mw_jwt_get_claims(req);
```
`secret`은 널로 끝나는 문자열입니다. 내부에서 복사해 두므로 호출자의 버퍼는 호출이 끝난 뒤까지 유지할 필요가 없습니다. 서로 다른 시크릿마다 복사본 하나를 프로세스가 끝날 때까지 보관하며, 같은 시크릿을 다시 등록하면 새로 할당하지 않고 같은 미들웨어를 반환합니다. 한 프로세스에서 등록할 수 있는 서로 다른 시크릿은 최대 8개입니다.

`cwist_jwt_claims_get(claims, key)`는 문자열 클레임만 반환합니다. `cwist_jwt_claims_json()`(`cwist/security/jwt/jwt.h`)은 검증된 페이로드 전체를 cJSON 객체로 반환하므로 숫자, 불리언, 배열, 중첩 객체도 읽을 수 있습니다.
```c
const cJSON *cwist_jwt_claims_json(const cwist_jwt_claims *claims);

const cJSON *exp = cJSON_GetObjectItemCaseSensitive(cwist_jwt_claims_json(claims), "exp");
```
이 객체는 `cwist_jwt_claims_destroy()`가 호출될 때까지 빌려 쓰는 것이며, 미들웨어가 만든 클레임이라면 체인이 JWT 미들웨어로 돌아올 때 파괴됩니다. 수정하거나 삭제하면 안 되고, 더 오래 보관하려면 `cJSON_Duplicate()`로 복사하세요. `claims`가 NULL이면 NULL을 반환합니다.

### 압축 미들웨어
`Accept-Encoding`을 확인하고, 등록된 백엔드로 응답 본문을 압축한 뒤 `Content-Encoding`을 추가합니다. 미들웨어를 만들 때 등록된 백엔드가 없으면 내장 백엔드인 brotli, zstd, gzip, deflate를 등록합니다. 클라이언트가 같은 우선순위를 매긴 경우에는 이 순서대로 고릅니다. 원하는 백엔드만 쓰려면 `cwist_mw_compress()`보다 먼저 `cwist_compress_register_backend()`를 호출하세요. 본문이 `min_body_size` 바이트 이상일 때만 압축합니다. `cwist_async_defer()`로 지연시킨 응답은 압축하지 않고 보냅니다. 핸들러가 응답을 지연시키는 순간부터 그 응답은 완료 처리 쪽 소유이기 때문입니다.
```c
cwist_app_use(app, cwist_mw_compress(1024)); /* 1 KiB 이상인 응답을 압축 */
```

### OpenTelemetry 트레이싱 미들웨어
*헤더:* `<cwist/sys/app/middleware.h>`, `<cwist/sys/app/otel.h>`

요청마다 나머지 미들웨어 체인을 감싸는 `SERVER` 스팬(메서드, 경로, 상태 코드, 시작 및 종료 시각)을 기록하고, 각 워커 프로세스의 백그라운드 스레드에서 OTLP/HTTP JSON 배치로 내보냅니다. 요청에 유효한 W3C `traceparent` 헤더가 있으면 호출자의 트레이스를 이어가고, 없으면 새 트레이스를 시작합니다. 내보내기는 fail-open 방식으로 동작하므로 큐가 가득 차면 가장 오래된 스팬을 버리고 전송이 실패하면 배치를 버리며, 요청 처리가 느려지거나 실패하지 않습니다. 프로세스당 익스포터는 하나뿐이며 첫 `cwist_mw_otel_trace()` 호출이 설정을 확정하고 이후 호출은 같은 미들웨어를 반환합니다.
```c
typedef struct {
    const char *endpoint;     /* OTLP/HTTP traces URL. 기본값 "http://localhost:4318/v1/traces" */
    const char *service_name; /* service.name 속성. 기본값 "cwist" */
    size_t queue_cap;         /* 프로세스당 버퍼링할 스팬 수. 기본값 512 */
    size_t batch_size;        /* 내보내기 요청당 스팬 수. 기본값 64 */
} cwist_otel_cfg_t;

cwist_middleware_func cwist_mw_otel_trace(const cwist_otel_cfg_t *cfg);
const char *cwist_mw_otel_get_trace_id(const cwist_http_request *req);
cwist_error_t cwist_otel_set_header(const char *name, const char *value);
```
`cwist_mw_otel_get_trace_id()`는 활성 요청 스팬의 32자리 소문자 16진수 트레이스 ID를 반환하며, `req`가 현재 스레드에서 이 미들웨어 뒤에서 실행 중이지 않으면 `NULL`을 반환합니다.

`<cwist/sys/app/otel.h>`에 선언된 `cwist_otel_set_header()`는 컬렉터 인증(`"Authorization"`, `"Bearer <token>"`)이나 테넌트 라우팅용 사용자 지정 HTTP 헤더를 OTLP/HTTP 스팬 내보내기 요청에 추가하거나 갱신합니다. `cwist_mw_otel_trace()` 호출 전후 언제든 호출할 수 있습니다. 헤더 이름과 값은 CR/LF 및 제어 문자 주입(이름의 `:` 포함)을 검사하며, `value`에 `NULL`을 넘기면 기존 `name` 헤더를 제거합니다. 저장된 문자열은 full-GC 모드에서 소유권 해제 처리되며 프로세스 종료 시 해제됩니다. 성공 시 `CWIST_SUCCESS`, 잘못된 입력 시 `CWIST_ERROR_INVALID_PARAM`, 할당 실패 시 `CWIST_ERROR_NOMEM`을 반환합니다.

## 커스텀 미들웨어 만들기
미들웨어는 `req`, `res`, `next` 콜백을 받는 함수입니다.

**스레드 안전성 참고**: 미들웨어는 멀티스레드 환경에서 실행됩니다. 공유 자원에 접근할 때는 반드시 동기화해야 합니다.

```c
static pthread_mutex_t count_mutex = PTHREAD_MUTEX_INITIALIZER;
static int total_requests = 0;

void my_middleware(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    pthread_mutex_lock(&count_mutex);
    total_requests++;
    pthread_mutex_unlock(&count_mutex);
    
    next(req, res);
}
```


