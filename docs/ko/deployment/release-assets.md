# 사전 빌드 릴리스 에셋

게시된 모든 GitHub 릴리스에는 소스 tarball `cwist-<version>.tar.gz`와 함께, CI가 빌드하고 검증한
사전 빌드 타깃이 올라갑니다. `.github/workflows/release-assets.yml`은 릴리스가 게시될 때 릴리스
태그에서 이 타깃을 빌드하고, 하나씩 스모크 테스트를 한 뒤 체크섬 파일과 함께 첨부합니다.
`<version>`은 태그에서 맨 앞의 `v`를 뗀 값입니다(`v4`는 `4`, `v4.1`은 `4.1`).

| 에셋 | 내용 | 빌드 환경 |
| --- | --- | --- |
| `cwist-<version>-fat-linux-x86_64.tar.gz` | `make fat-dist` 번들, BoringSSL | ubuntu-22.04, gcc |
| `cwist-<version>-fat-linux-x86_64-mbedtls.tar.gz` | `make CWIST_TLS=mbedtls CWIST_HTTP3=0 fat-dist` 번들 | ubuntu-22.04, gcc |
| `cwist-<version>-fat-linux-aarch64.tar.gz` | `make CROSS_COMPILE=aarch64-linux-gnu- fat-dist` 번들 | ubuntu-22.04, 크로스 gcc |
| `cwist-<version>-fat-macos-arm64.tar.gz` | `make fat-dist` 번들(libtool 병합) | macos-15, Apple clang |
| `cwist-<version>-amalgamation-linux.tar.gz` | `make amalgamation`: `cwist.c`와 `include/` | ubuntu-22.04 |
| `cwist-<version>-amalgamation-linux-tiny.tar.gz` | `make CWIST_TINY=1 amalgamation` | ubuntu-22.04 |
| `cwist-wasm-<version>.tgz` | `make wasm-dist`: cwist-wasm npm 패키지 | ubuntu-latest, Emscripten 5.0.0 |
| `cwist-<version>-assets-SHA256SUMS` | 위 모든 에셋의 sha256 | |

소스 tarball은 이 워크플로가 빌드하지 않습니다. 메인테이너가 직접 올리며, Homebrew formula가 그
체크섬을 고정합니다.

## 릴리스 브랜치 정책

안정 버전 태그와 GitHub 릴리스는 `main`에서만 만듭니다. `dev`는 통합 브랜치이므로 안정 릴리스
태그를 `dev`에 달면 절대 안 됩니다. 넣으려는 수정을 `main`으로 체리픽하고, 필수 검사가 모두 통과할
때까지 기다린 다음, 같은 `main` 커밋에서 태그와 릴리스, 소스 tarball을 만드세요. `dev`나 아직
머지되지 않은 수정 브랜치에서 안정 릴리스를 게시하지 마세요.

## 릴리스 노트의 플랫폼 지원 범위

릴리스 노트에는 관련된 호스트 플랫폼과 임베디드 플랫폼 지원 현황을 적어야 합니다. 베어메탈 지원
범위를 다룰 때는 `docs/embedded/stm32.md`로 링크하고, 검증한 STM32F769I-DISCO 타깃, raw lwIP HTTP,
mbedTLS HTTPS, 정적 연결 풀, 스트리밍 응답을 밝히세요. 실제 보드에서 검증한 것과 QEMU 검사, 크로스
빌드 검사를 구분해서 적으세요.

## fat 번들 사용하기

번들을 풀면 `cwist-<version>-fat-<target>/` 아래에 `lib/libcwist.a`와 `include/`가 생깁니다.
`lib/libcwist.a`에는 CWIST와 함께 벤더링한 아카이브가 모두 들어 있습니다. 외부에서 가져와야 하는
것은 시스템 라이브러리뿐입니다.

```sh
cc -O2 -std=gnu17 -Icwist-4-fat-linux-x86_64/include -o app main.c \
  cwist-4-fat-linux-x86_64/lib/libcwist.a \
  $(pkg-config --libs libcurl libnghttp2 libbrotlienc libbrotlicommon libbrotlidec libzstd) \
  -pthread -ldl -lm -lstdc++ -lz
```

macOS에서는 `-ldl -lstdc++`를 `-lc++`로 바꿉니다. `scripts/ci/bundle_smoke.sh`가 번들을 첨부하기
전에 모든 번들에 실행하는 링크 명령이 바로 이것입니다. amalgamation도 같은 명령을 실행하며, 이때는
`cwist.o`를 아카이브 앞에 링크합니다.

- **CPU 기준.** 번들은 `CWIST_PORTABLE=1`로 빌드합니다. `-march=native`를 쓰지 않으므로 대상
  아키텍처의 어떤 CPU에서도 실행됩니다. 호스트에 맞춰 튜닝한 코드가 필요하면 소스에서 빌드하세요.
- **glibc.** Linux 번들은 Ubuntu 22.04(glibc 2.35)에서 빌드하며 그보다 새로운 glibc 심볼을
  참조하지 않으므로, 해당 릴리스와 그 이후 버전에서 링크됩니다.
- **armhf 번들 없음.** libttak은 아직 32비트 ARM에서 빌드되지 않습니다. `src/accel/accel_cpu.c`가
  `__int128`을 요구하기 때문입니다.

## amalgamation 사용하기

amalgamation에는 CWIST 코드만 들어 있습니다. 벤더링한 라이브러리는 여전히 같은 구성의 fat 번들에서
링크해야 합니다. 예를 들어 기본 amalgamation은 `fat-linux-x86_64`와 함께 씁니다. 컴파일 명령에는
`-I` 하나와 파일 하나만 있으면 됩니다.

```sh
gcc -O2 -std=gnu17 -Ibundle/include -pthread -c bundle/cwist.c -o cwist.o
```

빌드에 쓴 Linux 플랫폼 정의가 들어 있어서 이름에 `linux`가 붙습니다.

## 다시 실행하기

이 워크플로는 기존 태그를 지정해서 수동으로 시작할 수 있습니다(Actions, "Release assets", Run
workflow). 예를 들어 워크플로가 생기기 전에 게시한 릴리스에 에셋을 첨부할 때 씁니다. 에셋은 모든
빌드와 스모크 테스트가 통과한 뒤에만 업로드하며, 다시 실행하면 이 워크플로가 관리하는 에셋을
교체합니다.
