# 웹 서버 벤치마크 방법론

이 문서는 `benchmarks/webserver.json`에 기록하고 `docs/webserver-benchmark-trends.svg`로 렌더링하는
CWIST, Actix, Axum, Gin, Spring Boot 비교를 정확히 어떻게 만드는지 설명합니다. 공개한 모든 수치를
재현하고 검증할 수 있게 하려는 것입니다.

이 스위트는 GitHub Actions의 `ubuntu-latest`에서 실행합니다. 해당 작업은
`.github/workflows/bsd-kqueue-benchmarks.yml`의 `web-server-benchmark`입니다. 다섯 서버는 모두
워크플로가 인라인으로 생성하는 최소한의 `GET / -> "Hello, World!"` 애플리케이션이며, 이 문서에 적힌
것 외에는 프레임워크별 튜닝을 하지 않습니다.

## 부하 프로파일

| 단계 | 명령 | 목적 |
|---|---|---|
| 워밍업 | `wrk -t12 -c400 -d10s http://127.0.0.1:$PORT/` | 결과를 버립니다. 계층형 JIT 런타임(JVM)이 정상 상태에 도달하게 합니다. 네 서버 모두에 똑같이 적용합니다. |
| 측정 | `wrk -t12 -c400 -d10s http://127.0.0.1:$PORT/` | `Requests/sec`와 평균 `Latency`를 기록합니다. |

**CPU 예산:** 모든 서버와 부하 생성기는 러너의 CPU 전체를 씁니다. CPU 고정도 없고 런타임별 스레드
상한도 없습니다. 런타임마다 자체 기본 또는 자동 워커 수를 씁니다(CWIST `CWIST_WORKERS=auto`, Tokio
`available_parallelism`, Go `GOMAXPROCS=default`, Netty `ioWorkerCount=nproc`). 이렇게 해야 비교가
공정합니다. 어떤 프레임워크도 다른 프레임워크에는 없는 수동 튜닝의 이점을 얻지 못합니다.

- 서버 시작은 고정된 sleep이 아니라 준비 상태 확인 루프로 기다립니다. `curl`로 폴링하며 JVM은 최대
  90초까지 기다립니다.
- **최대 RSS**는 측정 실행 직후에 `ps -o rss=`로 샘플링합니다.
- **컨텍스트 스위치**(`ps`의 `nvcsw + nivcsw`)는 측정 구간에서만 셉니다. 카운터 기준값은 워밍업이
  *끝난 뒤에* 잡습니다.

### 컨텍스트 스위치 열 해석하기

CWIST classic(`CWIST_C1M_MODE=0`)은 이 비교표에서 유일하게 연결마다 스레드 하나를 쓰는 블로킹
서버입니다. 나머지 행은 모두 연결을 작은 스레드 풀에 멀티플렉싱합니다. 그 차이는 거의 전부 이 열에
나타나며, 이는 쓸데없는 작업 때문이 아니라 동시성 모델의 특성입니다.

- classic은 요청마다 자발적 스위치를 한 번 치릅니다. `recv`에서 블로킹된 워커는 자기 연결의 요청이
  도착하면 깨어납니다. 이것이 블로킹 모델의 하한이며, 서빙 경로의 어느 것도 스위치를 한 번 더 만들지
  않습니다. 응답 전송은 `MSG_DONTWAIT`를 쓰고, 인라인 poll 폴백은 클라이언트가 정말로 느릴 때만
  동작합니다.
- CWIST C1M과 비동기 런타임은 한 번 깨어날 때 요청 여러 개를 배치로 처리하므로 요청당 스위치 수가
  훨씬 적습니다.

원인은 CPU 쿼터를 제한한 상태에서 워크로드를 다시 실행하고 스레드별 자발적 카운터와 비자발적
카운터를 나누어 보는 방법으로 확인했습니다. classic의 스위치는 거의 모두 자발적인 recv 웨이크업, 즉
모델의 하한이며, 풀은 스레드 생성 실패 없이 연결당 워커 하나까지 늘어납니다. 컨텍스트 스위치가 적은
동작은 기본 프로파일인 C1M의 몫입니다. classic은 그 대신 낮은 동시성에서의 지연 시간 특성을 얻으며,
튜닝한 `wrk -t4 -c100` 실행이 이를 보여 줍니다.

### 튜닝한 저지연 실행

CWIST와 Spring Boot는 `wrk -t4 -c100 -d10s`로 각각 한 번 더 측정하며, 측정마다 전용 프로세스를
씁니다. 이 프로파일은 위의 주 프로파일 `-t12 -c400`보다 동시성이 낮습니다. Spring Boot는 주 실행에 쓴
것과 같은 학습된 AOT 캐시를 재생하면서 새로 부팅하므로, CWIST도 치르지 않는 두 번째 콜드 스타트
비용을 치르지 않습니다. 이 프로파일은 CWIST가 자체적으로 공개해 온 저지연 프로파일입니다. Spring
Boot도 똑같이 다루어야 "튜닝한" 수치끼리 비교할 수 있으며, 그러지 않으면 CWIST의 최선의 경우를
Spring을 측정한 적도 없는 조건의 수치 옆에 놓게 됩니다. Axum과 Gin은 아직 이 두 번째 측정에 들어
있지 않습니다.

## CWIST

- 체크아웃한 커밋에서 빌드합니다. `make`를 실행한 다음 벤치 서버를 `gcc -O3`로 `libcwist.a`에
  링크합니다.
- `9091` 포트에서 리슨합니다.

## Actix

- `actix-web = "4"`, `cargo build --release`.
- `9095` 포트에서 리슨합니다.

## Axum

- `axum = "0.7"`, `tokio = "1"`(`full` 피처), `cargo build --release`.
- `9092` 포트에서 리슨합니다.

## Gin(Go)

- `actions/setup-go`가 준비한 Go 툴체인(Go **1.22**)에서 `github.com/gin-gonic/gin` **v1.10.0**을
  씁니다. `gin.ReleaseMode`로 `go build`하며, 그 아래에서는 기본 `net/http` 서버가 동작합니다.
- `9094` 포트에서 리슨합니다.

## Spring Boot(JVM 공정성 설정)

JVM은 한 번 측정하고 끝낼 수 있는 런타임이 아닙니다. 짧은 실행에서는 계층형 JIT 컴파일, 힙 크기
조정, 클래스 로딩이 결과를 좌우합니다. 그래서 이 스위트는 다음 항목을 고정하고 *기록*합니다.

벤치마크 대상 스택은 **Reactor Netty 위의 Spring WebFlux**, 즉 Spring의 리액티브 이벤트 루프
서버입니다. 요청마다 스레드 하나를 쓰는 Tomcat 서블릿 컨테이너 위의 Spring MVC가 아닙니다. 비동기
서버인 CWIST(io_uring 또는 epoll)와 Axum(tokio)에 견줄 Java 쪽 비교 대상으로는 Netty의 이벤트 루프가
알맞습니다. 이벤트 루프에 더해 **가상 스레드도 켭니다**(`spring.threads.virtual.enabled=true`,
Project Loom). 그러면 Netty 이벤트 루프 밖으로 넘기는 작업이 크기가 제한된 플랫폼 스레드 풀이 아니라
Loom 가상 스레드에서 실행됩니다.

| 설정 | 값 |
|---|---|
| Java | Temurin **21**(`actions/setup-java`) |
| Spring Boot | **3.2.3**(`spring-boot-starter-webflux`) |
| 서버 | **Reactor Netty**(이벤트 루프, 논블로킹 I/O) |
| 가상 스레드 | **켜짐**: `spring.threads.virtual.enabled=true`(Project Loom) |
| JVM 옵션 | `-Xms512m -Xmx512m`(고정 힙. 측정 중 크기 조정으로 인한 노이즈 없음) |
| AOT 캐시 | **CDS**: 학습 실행은 `-XX:ArchiveClassesAtExit=app.jsa`를 쓰고 SIGTERM으로 정상 종료하며, 측정 실행은 `-XX:SharedArchiveFile=app.jsa`를 재생 |
| 워밍업 | 10초 `wrk` 실행, 결과는 버림(위 참고) |
| 포트 | `9093` |

Spring 실행 명령 전체는 다음과 같습니다.

```
java -Xms512m -Xmx512m -XX:SharedArchiveFile=app.jsa -jar spring-bench-0.0.1-SNAPSHOT.jar
```

## 기록하는 메타데이터

`benchmarks/webserver.json`에 추가하는 모든 측정값에는 수치와 함께 런타임 정보가 들어갑니다. 따라서
결과가 req/s 수치 하나만 동떨어져 남는 일이 없습니다.

```json
{
  "wrk_profile": "wrk -t12 -c400 -d10s (after 10s warmup, warmup discarded)",
  "go_env": {
    "go_version": "go version go1.22.x linux/amd64",
    "framework": "Gin v1.10.0 (gin-gonic/gin, release mode)"
  },
  "spring_env": {
    "java_version": "openjdk version \"21.x\" ... (Temurin)",
    "spring_boot_version": "3.2.3",
    "stack": "Spring WebFlux + Reactor Netty (event loop, virtual threads enabled)",
    "jvm_opts": "-Xms512m -Xmx512m -XX:SharedArchiveFile=... (CDS AOT cache)",
    "virtual_threads": true,
    "aot_cache": "CDS (-XX:ArchiveClassesAtExit training run + -XX:SharedArchiveFile replay)"
  }
}
```

`scripts/ci/benchmark.py render`는 이 환경 블록을 SVG 하단과 README의 벤치마크 요약에 출력합니다.

## 지연 시간 분포 차트

`docs/webserver-latency-distribution.svg`는 각 서버의 지연 시간 분포를 밀도 곡선으로 그립니다. 이
파일은 README에서 막대 차트 추이 SVG 바로 아래에 링크되어 있습니다. 덕분에 꼬리의 P99.999 수치뿐
아니라 꼬리의 *모양*도 한눈에 볼 수 있습니다. 비교 대상은 위 요약 표와 같은 다섯 서버(`cwist`,
`cwist_c1m`, `axum`, `gin`, `spring`)입니다. 동시성이 더 낮은 다른 부하 프로파일을 쓰는 `_tuned`
항목과, 옵트인 방식의 실험적 A/B 항목(`cwist_c1m_arena1`, `cwist_sharded`)은 제외합니다. 따라서 이
차트는 언제나 동일한 `wrk -t12 -c400 -d10s` 프로파일로 실행한 결과끼리만 비교합니다.

이 차트는 **원시 데이터가 아니라 재구성한 것**입니다. wrk는 백분위수만 보고하고, 그 바탕이 되는
요청별 샘플은 절대 보고하지 않습니다. 보고하는 백분위수는 min, p50, p75, p90, p99, p99.9, p99.99,
p99.999, max이며, 이제 워크플로의 `parse_wrk()`가 이를 모두 수집합니다
(`.github/workflows/bsd-kqueue-benchmarks.yml` 참고). `scripts/ci/benchmark.py`의
`_inverse_cdf_samples`는 알려진 백분위수 지점 사이에서 역 CDF를 선형 보간해 대표 샘플 집합을
합성하고, 그 위에 표준 가우시안 KDE(`_gaussian_kde`, 대역폭은 Silverman의 경험 법칙)를 적용합니다.
x축에는 `log1p(ms)`를 씁니다. Gin과 Spring Boot의 긴 꼬리 때문에 더 좁은 CWIST와 Axum의 곡선이 왼쪽
끝에서 알아볼 수 없는 뾰족한 모양으로 눌리지 않게 하려는 것입니다. 곡선 모양은 정확한 값이 아니라
대표적인 형태로 받아들이세요. 백분위수 데이터가 더 성긴 서버도 렌더링되기는 하지만, 보간에 쓸
기준점이 적습니다. 새로 추가된 p75, p999, p9999, min, max 필드가 없는 예전 기록 행이 그런 경우입니다.

## 알려진 제한 사항

- GitHub 호스팅 러너는 여럿이 공유하고 노이즈가 많은 **4 vCPU** 머신입니다. 절대 수치는 실험실
  수준의 측정값이 아니라 추이 데이터로 다루세요. 서로 다른 머신에서 나온 항목을 직접 비교하는 일이
  없도록 항목마다 `runner_hw`(vCPU 수와 CPU 모델)를 정확히 기록합니다. 코어를 온전히 쓰는 로컬 머신은
  같은 프로파일을 CI 러너보다 몇 배나 빠르게 처리합니다. `runner_hw`가 다른 항목 사이에서 수치가
  떨어졌다면 그것은 코드가 아니라 머신의 차이입니다.
- JVM의 RSS에는 설계상 예약한 힙(`-Xms512m`)이 포함됩니다. 이는 런타임 모델의 실제 비용이므로 있는
  그대로 보고합니다.
- 이 워크로드는 평문 라우팅 처리량만 측정합니다. TLS, JSON 직렬화, 데이터베이스 접근은 없습니다.
