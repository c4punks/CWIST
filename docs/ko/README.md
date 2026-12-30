# CWIST 문서 지도

CWIST를 배우고 사용하고 확장하는 데 필요한 문서를 권장하는 읽기 순서대로 정리했습니다.

이 디렉터리는 [docs/](../README.md)의 한국어 번역입니다. 기준은 영어 문서이며, 두 문서의 내용이
다르면 영어 문서를 따릅니다.

## 1. 시작하기

* [README](../../README.md): 설치, hello world, 기능 소개, 벤치마크.
* [튜토리얼 시리즈](../../tutorials/README.md): 실습 모듈 30개. 디렉터리마다 바로 실행할 수 있는
  `main.c`와 `CMakeLists.txt`, 단계별 가이드가 들어 있습니다.
  [01-hello-world](../../tutorials/01-hello-world/README.md)부터 번호 순서대로 따라가세요.
  뒤쪽 모듈은 앞에서 다룬 개념을 안다고 가정합니다.

## 2. 작업별 가이드

여러 서브시스템을 함께 다루는 긴 안내서입니다.

* [Wasmtime 어플라이언스 배포](deployment/wasmtime-appliance.md): WASI 예제의 빌드, 격리된 상태,
  재시작 검증, 백업, 롤백.
* [TLS 인증서 핫 리로드](decisions/0002-tls-hot-reload-stek.md): 동작 중인 리스너에서 연결을
  끊지 않고 인증서를 교체하는 방법과 STEK 및 세션 재개 동작.
* [무중단 재시작](deployment/zero-downtime-restart.md): SO_REUSEPORT 소켓 핸드오프, 드레인 순서,
  systemd 연동, HTTP/3 동작.
* [사전 빌드 릴리스 에셋](deployment/release-assets.md): 릴리스마다 첨부되는 플랫폼별 fat 번들,
  amalgamation, cwist-wasm.
* [컴파일 타임 빌드 옵션](build-options.md): 서브시스템별 기능 옵션과 옵트인 방식의 SQLite FTS5
  빌드.
* [베어메탈 STM32](embedded/stm32.md): Cortex-M 빌드, 결정적 메모리, raw lwIP 기반 HTTP와 TLS,
  NUCLEO-H743ZI2 연동.
* [CWIST로 CRUD 블로그 만들기](tutorials/blog-crud.md): 라우팅, SQLite, JSON.
* [NATS 연동](tutorials/nats-integration.md): 핸들러에서 메시지 보내기.
* [WebTransport 서버](tutorials/webtransport-server.md): 실험적인 HTTP/3 데이터그램 및 스트림
  API.
* [OpenAPI와 Swagger UI](tutorials/openapi-swagger.md): 라우트에 어노테이션을 달고
  `openapi.json`을 생성해 대화형 문서 페이지를 제공합니다.
* [CWIST 튜토리얼(한 페이지)](../tutorial/korean/cwist_tutorial.md): 파일 하나로 압축한
  튜토리얼.

## 3. API 레퍼런스

* [API 모듈 색인](API.md): `docs/api/` 아래의 모듈별 문서.
* [한눈에 보는 레퍼런스](api-quickref.md): 공개 함수를 파일 하나에 나열한 목록.
* [REFERENCE.md](REFERENCE.md): 아키텍처와 동작 레퍼런스.
* [런타임 설정](runtime-config.md): 모든 `CWIST_*` 환경 변수와 기본값, 그리고 v4가 각 변수에
  대해 보장하는 내용.
* [Doxygen HTML](https://c4punks.github.io/CWIST/): 주석이 달린 공개 헤더(`include/cwist/`)에서
  생성한 문서.

## 4. 실행 가능한 예제

[`example/`](../../example/) 아래에 있는 독립 실행형 데모입니다.

| 예제 | 보여 주는 내용 |
|---------|--------------|
| [simple-server](../../example/simple-server) | 최소 HTTP 서버 |
| [rust-hello](../../example/rust-hello), [zig-hello](../../example/zig-hello), [d-hello](../../example/d-hello), [js-hello](../../example/js-hello) | 언어 바인딩으로 만든 hello world 서버 |
| [stm32](../../example/stm32) | raw lwIP 위에서 동작하는 NUCLEO-H743ZI2 베어메탈 HTTP |
| [http](../../example/http) | 단계별 HTTP 기능 |
| [db](../../example/db), [db-crypt](../../example/db-crypt) | SQLite 연동, 투명한 컬럼 암호화 |
| [jwt](../../example/jwt) | 토큰 발급과 검증 |
| [websocket, othello-web](../../example/othello-web) | WebSocket 게임 서버 |
| [livemsg-websocket](../../example/livemsg-websocket), [livemsg-webrtc](../../example/livemsg-webrtc) | 전송 방식에 독립적인 실험적 JSON 에코 |
| [rps-showcase](../../example/rps-showcase) | 정적 캐싱과 처리량 데모 |
| [json-builder](../../example/json-builder), [html](../../example/html), [template](../../example/template) | 렌더링 헬퍼 |
| [micro](../../example/micro), [mem](../../example/mem), [siphash](../../example/siphash), [sstring](../../example/sstring) | 핵심 유틸리티 |
| [cde-json-viewer](../../example/cde-json-viewer) | JSON 뷰어 앱 |
| [webtransport](../../example/webtransport) | 실험적 WebTransport |

## 5. 벤치마크와 측정 방법

* [웹 서버 벤치마크 방법론](webserver-benchmark.md): README에 실린 CI 수치를 만드는 방법.
* [soak 테스트](soak-testing.md): v4.0 릴리스를 위한 지속 부하 누수 및 성능 저하 게이트와
  PASS, FAIL 기준(`scripts/ci/soak.sh`).
* [benchmark-trends.svg](../benchmark-trends.svg), [webserver-benchmark-trends.svg](../webserver-benchmark-trends.svg):
  CI 수치의 변화 추이.

## 6. 참고 자료

* [Mux 라우터 알고리즘 노트](references/mux_algorithm_references.md)
* [릴리스 코드네임 순서 규격](versioning.md): 순차 전파 규칙과 API 안정성 게이트.
* [메인테이너 정책](maintaining.md): 릴리스 범위, 의존성 고정 버전과 패치, 릴리스 절차, 문서
  언어 규칙.
* [ROADMAP.md](../../ROADMAP.md): 기능 현황과 v3.4 마일스톤 계획.
