# durable 큐 필수 게이트

`tests/test_durable_queue.c`는 Redis와 NATS JetStream에서 enqueue, claim, ack 동작과 nack 재전달,
visibility 타임아웃, dead-letter 동작을 검증합니다. 로컬에서 `make test`를 실행할 때는 서버가
없어도 실패하지 않습니다.

`CWIST_TEST_REQUIRE_DURABLE_QUEUE=1`을 설정하면 서버가 없는 경우, JetStream을 쓸 수 없는 경우, 큐
팩토리 오류, 시나리오 실패가 모두 테스트 실패로 처리됩니다. 성공하려면 두 백엔드가 모든 시나리오를
실행해야 합니다. 설정하지 않거나 빈 값이거나 `0`이면 기존의 선택적 동작을 유지하고, 그 밖의 비어
있지 않은 값은 strict 모드를 켭니다. Redis 팩토리 오류는 선택적 모드에서도 계속 실패로 처리됩니다.

## 로컬 실행

```sh
make test_durable_queue
CWIST_TEST_REQUIRE_DURABLE_QUEUE=1 ./test_durable_queue
```

이 바이너리는 기존 설정인 `CWIST_REDIS_HOST`, `CWIST_REDIS_PORT`, `CWIST_NATS_URL`을 따릅니다.
반드시 테스트용 인스턴스만 가리키게 하세요.

## 격리된 통합 게이트

`redis-server`, `nats-server`, Python 3을 설치한 다음 아래 명령을 실행합니다.

```sh
make test_durable_queue
python3 scripts/ci/durable_queue_gate.py
python3 -m unittest discover -s scripts/ci -p 'test_durable_queue_gate.py'
```

게이트는 루프백 전용 Redis와 NATS 자식 프로세스를 직접 띄웁니다. 서버가 없는 케이스를 실행하는
동안에도 사용하지 않는 임의의 포트를 예약하며, 기본적으로 6379번이나 4222번 포트는 절대 쓰지
않습니다. `CWIST_DQ_REDIS_PORT`, `CWIST_DQ_NATS_PORT`, `CWIST_DQ_NOJS_PORT`로 포트를 직접 지정할
수도 있는데, 이때는 사용 중이 아닌 포트여야 합니다. 포트가 사용 중이면 테스트 요청을 하나도 보내기
전에 실패합니다. `CWIST_DQ_REDIS_BIN`과 `CWIST_DQ_NATS_BIN`으로 브로커 실행 파일을 선택합니다.
시작 대기 시간은 `CWIST_DQ_READY_SECS`(기본값 20, 최대 120)로 제한하며, 테스트 실행마다 60초
타임아웃이 걸립니다.

모드는 다음 일곱 가지입니다.

1. 선택적 모드, 둘 다 없음: 종료 코드 0이고 skip 메시지 두 개가 나옵니다.
2. strict 모드, 둘 다 없음: 종료 코드 1이고 REQUIRED 진단 메시지 두 개가 나옵니다.
3. strict 모드, Redis는 실행 중이고 NATS는 없음: 종료 코드 1이며 Redis 테스트는 통과해야 합니다.
4. strict 모드, Redis는 실행 중이고 JetStream은 꺼짐: 종료 코드 1이며 Redis 테스트는 통과해야 합니다.
5. strict 모드, Redis와 JetStream 모두 실행 중: 종료 코드 0이며 두 스위트 모두 통과해야 합니다.
6. strict 모드, Redis는 없고 JetStream은 실행 중: 종료 코드 1이며 NATS 테스트는 통과해야 합니다.
7. 명시적인 선택적 모드(`0`), 둘 다 없음: 종료 코드 0이고 skip 메시지 두 개가 나옵니다.

실패해야 하는 케이스는 종료 코드가 정확히 1이고 지정된 진단 메시지가 나와야 통과합니다. 크래시나
타임아웃은 인정하지 않습니다. 임시 데이터와 게이트가 띄운 자식 프로세스는 성공, 실패, INT, TERM 중
어느 경우에도 정리합니다. 로컬 게이트는 `FLUSHALL`을 실행하지 않고, 외부 브로커를 종료하지 않으며,
전역 설치를 하거나 프로덕션 큐 API를 변경하지도 않습니다.

## CI

`.github/workflows/durable-queue.yml`은 Ubuntu 러너에 체크섬으로 고정한 Redis 8.0.3과 NATS
2.12.3을 설치하고, 실제 테스트 바이너리를 빌드한 뒤, 헬퍼 테스트와 위와 같은 일곱 모드 게이트를
실제 서버로 실행합니다. 이 job은 `contents: read` 권한만 요청하며 제한 시간은 30분입니다. 여기서
테스트하는 것은 기존 큐 시나리오이며, 브로커 재시작 후의 durability나 크래시 복구 동작은 테스트하지
않습니다.
