# CWIST API 문서

CWIST 라이브러리 레퍼런스에 오신 것을 환영합니다. 아래 모듈 색인에서 시작하거나, 함수
시그니처만 필요하다면 [한눈에 보는 레퍼런스](api-quickref.md)로 바로 이동하세요.

## 모듈

*   **[프레임워크와 앱](api/app.md)**: 고수준 애플리케이션 추상화와 라우팅.
*   **[HTTP 코어](api/http.md)**: 저수준 HTTP 구조체와 파싱.
*   **[HTTPS](api/https.md)**: 보안 SSL/TLS 전송 계층.
*   **[HTTP/3와 HTTP 클라이언트](api/http3-client.md)**: `lsquic` 기반 HTTP/3 서버와 클라이언트, QUIC 데이터그램, WebTransport, 동기식 HTTP/1.1 및 HTTP/2 클라이언트.
*   **[데이터베이스](api/sql.md)**: SQLite3 데이터베이스 래퍼와 스키마 마이그레이션.
*   **[데이터베이스 드라이버와 풀](api/db-drivers.md)**: SQLite, PostgreSQL, MySQL/MariaDB 드라이버와 커넥션 풀, 마이그레이션, NukeDB, 블롭 암호화, 데이터베이스 동기화.
*   **[ORM](api/orm.md)**: Unix 도메인 소켓 기반 ORM 계층.
*   **[쿼리와 URI](api/query.md)**: 쿼리 문자열 파싱과 URI 유틸리티.
*   **[SString](api/sstring.md)**: 안전한 동적 문자열 처리.
*   **[JSON](api/json.md)**: JSON 생성과 복구(healing) 헬퍼.
*   **[검증과 템플릿](api/validation-and-templates.md)**: 요청 구조체 바인딩, HTML 템플릿 엔진, Zod 검증, JSON 복구, 멀티파트 파싱.
*   **[HTML 컴포넌트](api/html.md)**: 재사용 가능한 HTML 렌더 단위, 컴포넌트 범위 CSS, 페이지와 프래그먼트 응답.
*   **[미들웨어](api/middleware.md)**: 미들웨어 파이프라인, 내장 미들웨어, OpenTelemetry 트레이싱.
*   **[보안과 운영](api/security-and-ops.md)**: JWT 인증, WAF-lite, CSRF 보호, `.env` 설정, BDR 캐시, OpenAPI 3.1, 시퀀스 봉투, 아레나 할당기.
*   **[GraphQL](api/graphql.md)**: GraphQL 쿼리, 뮤테이션, `graphql-transport-ws` 구독.
*   **[gRPC와 Protobuf](api/grpc.md)**: gRPC 서버, HTTP/2 클라이언트, 로드밸런싱 채널, Protobuf 와이어 헬퍼.
*   **[WebSocket](api/websocket.md)**: WebSocket 업그레이드와 프레이밍.
*   **[실시간 메시징과 프록시](api/realtime-messaging.md)**: Redis RESP2 클라이언트와 풀, NATS 클라이언트, WebRTC DataChannel 서버, 리버스 프록시.
*   **[작업 큐, 비동기 I/O와 lwIP](api/jobs-and-io.md)**: Redis/NATS 영속 작업 큐, 스케줄러, 비동기 I/O 큐, `io_uring` SQPOLL, lwIP TCP 어댑터.
*   **[라이브 메시지](api/livemsg.md)**: WebSocket과 WebRTC DataChannel 위의 실험적 메시지 런타임.
*   **[Server-Sent Events](api/sse.md)**: 이벤트 스트림 응답과 실시간 스트림.
*   **[쿠키](api/cookie.md)**: Cookie 헤더 파싱과 Set-Cookie 생성.
*   **[WebAssembly](api/wasm.md)**: WASI 컴포넌트 파이프라인 기반 WebAssembly CWIST.
*   **[WASM 컴포넌트 모델](api/wasm-component.md)**: 브라우저, Node, 엣지 런타임을 위한 WIT 계약과 WASI 0.2/0.3 컴포넌트 구조.
*   **[WASI 타깃](api/wasi.md)**: `wasm32-wasip2` 소켓 타깃과 `wasm32-wasi` preview1 안내.

## 함께 보기

*   [docs/README.md](README.md): 문서 지도(튜토리얼, 가이드, 레퍼런스).
*   [Doxygen HTML](https://c4punks.github.io/CWIST/): 주석이 달린 헤더에서 생성한 문서.
