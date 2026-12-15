# CWIST 라이브러리 레퍼런스

CWIST는 안전하고 확장 가능한 웹 애플리케이션을 만드는 C 라이브러리입니다. 문자열 처리, HTTP와
HTTPS, URI 파싱, 데이터베이스 접근, 암호학적 해시 모듈이 들어 있습니다.

## 모듈

### 1. SString (스마트 문자열)
안전한 동적 문자열 구현입니다.
- **헤더:** `<cwist/core/sstring/sstring.h>`
- **기능:** 자동 크기 조절, 이어 붙이기, 안전한 조작.

### 2. HTTP 서버
멀티 프로세스와 멀티 스레드를 지원하는 HTTP 서버 프레임워크입니다.
- **헤더:** `<cwist/net/http/http.h>`
- **구조체:** `cwist_http_request`, `cwist_http_response`
- **기능:**
  - 요청 파싱
  - 응답 직렬화
  - 헤더와 상태 코드용 헬퍼 함수.

### 3. HTTPS 지원
BoringSSL을 사용하는 보안 전송 계층이며 양자 내성 암호(PQC)를 지원합니다.
- **헤더:** `<cwist/net/http/https.h>`
- **기능:**
  - `cwist_https_init_context`: 인증서와 키를 로드하고 TLS 1.3 이상을 강제합니다.
  - `cwist_https_accept`: SSL 핸드셰이크.
  - `cwist_https_send_response`: 암호화 전송.
  - `cwist_app_use_pqc_layer`: 하이브리드 PQC TLS(`X25519MLKEM768:X25519:P-256`)를 한 줄로 켜고, TLS 1.3 미만의 레거시 TLS를 끕니다.
  - **참고:** 내부 로직은 `cwist/http.h`를 재사용하고 그 위에 보안 계층을 더합니다.

### 4. 쿼리 파싱
`liburiparser`를 사용하는 견고한 쿼리 문자열 파서입니다.
- **헤더:** `<cwist/net/http/query.h>`
- **함수:** `void cwist_query_map_parse(map, raw_query)`
- **동작:** `key=value&key2=val2`를 해시 맵(SipHash)으로 파싱합니다.

### 5. 데이터베이스 (SQL)
영속 저장소로 쓰는 `sqlite3` 래퍼입니다.
- **헤더:** `<cwist/core/db/sql.h>`
- **기능:**
  - `cwist_db_open`: DB 파일에 연결합니다.
  - `cwist_db_exec`: 명령(CREATE, INSERT, UPDATE)을 실행합니다.
  - `cwist_db_query`: SELECT를 실행하고 결과를 `cJSON` 배열로 받습니다.

### 6. SipHash
해시 맵용 암호학적 해시 함수이며 쿼리와 헤더에서 사용합니다.
- **헤더:** `<cwist/core/siphash/siphash.h>`

### 7. 에러 처리
`cwist_error_t`를 사용하는 통합 에러 처리 시스템입니다.
- **헤더:** `<cwist/sys/err/cwist_err.h>`
- **기능:** 단순한 정수 코드나 복잡한 JSON 객체(예: OpenSSL, SQLite 에러)를 반환할 수 있습니다.
- **할당 실패:** CWIST는 공개 경로에서 절대 abort하지 않고, 실패한 할당을
  역참조하지도 않습니다. 설정 호출(`*_create`, `*_init`,
  `*_use_*`, setter)은 실패를 반환값으로 알리고
  이전 상태를 그대로 둡니다. 요청 경로에서는 해당 요청이 실패합니다.
  500 같은 에러 상태를 보내거나 연결을 닫습니다. 요청별 선택 기능은
  실패시키지 않고 건너뜁니다. 요청 ID, 정적 캐시, 세션 쿠키가
  빠집니다.

### 8. Big Dumb Reply (BDR)
비용이 큰 핸들러의 직렬화된 응답을 자동으로 캐시합니다.
- **헤더:** `<cwist/sys/app/big_dumb_reply.h>`
- **함수:** `cwist_bdr_get`, `cwist_bdr_put`, `cwist_bdr_set_limits`.
- **가드레일:** 항목은 설정 가능한 TTL이나 히트 예산을 넘기면 만료되고, 캐시는 소프트 바이트 상한(기본값 32 MiB)을 유지합니다. 애플리케이션별 동작은 `cwist_app_configure_bdr`로 조정하세요.
- **캐시 대상:** 캐시 키는 메서드, `Host`, 경로뿐입니다.
  그래서 다음 조건을 모두 만족할 때만 응답을 학습합니다.
  - 요청이 HTTP/1.1 `GET`이고 `Host`가 있으며 쿼리 문자열이 없고,
    `Cookie`, `Authorization`, `Range`, 조건부 `If-*` 필드가 하나도
    없습니다.
  - 핸들러가 지연 시간 임계값(기본값 10 ms)보다 오래 걸렸습니다.
  - 응답이 `200`이고 `Vary`와 `Set-Cookie` 헤더가 없으며,
    `Cache-Control`에 `private`, `no-store`, `no-cache`가 없고,
    본문이 파일 스트림이나 스트리밍(chunked) 본문이 아닙니다.
  - 라우트가 파일 엔드포인트가 아닙니다.

  학습은 classic(스레드 풀) 경로에서만 일어나고 C1M 경로는 읽기만
  합니다. `Cookie`, `Authorization`, `Range`, `If-*` 필드가 있는 요청에는
  캐시로 응답하지 않습니다. 항목의 키도 바이트 상한에
  포함하고 한 번만 본 경로는 따로 상한을 두므로, 고유한 경로가
  쏟아져도 캐시는 예산을 넘어 커지지 않습니다.
- **라우트를 캐시에서 제외하기:** 핸들러에서 `Cache-Control: no-store`를
  보내세요. 사용자별 콘텐츠라면 `private`을 보냅니다. 쿠키를 설정하는 응답은
  자동으로 제외합니다.

## LibTTAK 메모리 기능

CWIST는 libttak을 내장하고 libttak의 최신 메모리 런타임을 노출합니다.

- **세대별 아레나:** 정적 에셋과 캐시 항목을 `ttak_mem_tree`로 추적하고 세대 단위로 회수해 RSS가 급증하지 않게 합니다.
- **에포크 기반 회수:** 핫 리로드와 Big Dumb Reply 교체는 `ttak_epoch_enter/exit`를 호출하므로, 아레나가 교체될 때도 리더는 블로킹되지 않습니다.
- **분리 가능 메모리(detachable memory):** 제로 카피 HTTP 본문은 `ttak_detachable_mem_alloc`으로 할당합니다. 캐시한 슬라이스는 작은 detachable 캐시를 재사용하고 `cwist_http_response_set_body_ptr_managed`로 정리 훅을 등록합니다.

`example/rps-showcase/`에는 이 세 가지를 모두 조합해 부하 테스트 중에도 `/rps`를 포화 상태로 유지하는 실행 가능한 데모가 있습니다.

## 예제: Othello Web
`example/othello-web/`에 있습니다.
- **스택:** HTML, CSS, JS(프런트엔드), C(백엔드).
- **기능:**
  - HTTPS(포트 8443).
  - 멀티플레이(SQLite 기반).
  - 방 지원(`?room=ID` 사용).
  - 전략 힌트(프런트엔드 JS).

## 의존성
- `libssl-dev`(OpenSSL)
- `libcjson-dev`(JSON)
- `liburiparser-dev`(URI 파싱)
- `libsqlite3-dev`(데이터베이스)

## 빌드
`make`를 실행하면 정적 라이브러리 `libcwist.a`를 빌드합니다.
`make test`를 실행하면 단위 테스트를 실행합니다.
