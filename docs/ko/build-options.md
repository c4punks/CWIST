# 컴파일 타임 빌드 옵션

CWIST의 기능 설정값은 Make 변수로 지정합니다. 주요 서브시스템의 기본값은 아래 표와 같습니다. `CWIST_TINY=1`을 주면 HTTP/3, WebSocket, 데이터베이스, NATS, JWT, WebRTC, WebTransport의 기본값이 비활성으로 바뀝니다.

| 옵션 | 기본값 | 용도 |
| --- | --- | --- |
| `CWIST_HTTP3` | `1` | HTTP/3와 QUIC 지원을 빌드합니다. |
| `CWIST_WS` | `1` | WebSocket 지원을 빌드합니다. |
| `CWIST_DB` | `1` | SQLite, ORM, 데이터베이스 지원을 빌드합니다. |
| `CWIST_NATS` | `1` | NATS 지원을 빌드합니다. |
| `CWIST_JWT` | `1` | JWT 지원을 빌드합니다. |
| `CWIST_SQLITE_FTS5` | `0` | SQLite FTS5 가상 테이블과 `MATCH` 쿼리를 켭니다. |

FTS5는 다음 명령으로 켭니다.

```sh
make CWIST_SQLITE_FTS5=1
```

이 옵션은 저장소에 포함된 `lib/sqlite3/sqlite3.o`를 컴파일할 때만 `SQLITE_ENABLE_FTS5`를 추가합니다. 애플리케이션의 컴파일러 플래그는 바꾸지 않으며, 데이터베이스 서브시스템이 꺼져 있을 때 `CWIST_DB`를 켜지도 않습니다. 옵션 값을 바꾸면 선택한 설정으로 SQLite를 다시 빌드하므로 `make clean`을 실행하지 않아도 됩니다.

`CWIST_SQLITE_FTS5`에는 `0`과 `1`만 지정할 수 있습니다. 다른 값을 주면 빌드가 에러를 내고 멈춥니다.
