# 교체 가능한 TLS 백엔드 (CWIST_TLS)

CWIST는 TLS 및 암호화 백엔드를 정확히 하나만 링크하며, 빌드할 때 선택합니다.

```sh
make                          # CWIST_TLS=boringssl (기본값, 기존과 동일)
make CWIST_TLS=mbedtls        # mbedTLS 3.6 LTS (lib/mbedtls에 포함)
```

`CWIST_TLS=mbedtls`는 임베디드 타깃을 위한 설정입니다. mbedTLS 3.6은 순수 C로 작성된 LTS 릴리스이고
아카이브 크기가 BoringSSL에 비해 훨씬 작습니다. 이렇게 만든 `libcwist.a`에는 thin이든 fat이든
**BoringSSL 오브젝트나 심볼이 전혀 들어가지 않습니다**.

## 경계 계층(seam)

호출부는 OpenSSL 형태의 코드를 그대로 유지합니다. `CWIST_TLS=mbedtls`이면 Makefile이 인클루드 경로에
`lib/boringssl/include` 대신 `src/security/tls/shim/`을 넣습니다. 그래서 `<openssl/ssl.h>` 같은 헤더는
`src/security/tls/shim/openssl/`에 있는 shim 헤더로 연결됩니다. `SSL_*`, `HMAC_*`, `EVP_*` 이름은
각각 `cwist_mtls_*` 함수의 매크로 별칭이며, 이 함수는 `src/security/tls/backend_mbedtls.c`에서
mbedTLS 위에 실제로 구현되어 있습니다. 공개 헤더는 바뀌지 않으므로 API 기준선과 기존 애플리케이션은
영향을 받지 않습니다. `SSL`과 `SSL_CTX`는 불투명 typedef가 됩니다.

이 계층이 다루는 범위는 다음과 같습니다. 서버와 클라이언트의 TLS 1.2와 1.3, 인증서 체인과 키 로딩,
ALPN(HTTP/2), SNI, 세션 캐시, prefork 공유 세션 티켓, 인증서 핫 리로드,
에러 매핑(`SSL_get_error`, `ERR_*`), HMAC-SHA256(세션, seq_auth, JWT HS256), AES-256-CBC, `RAND_bytes`
뒤에 있는 fork 인식 CTR-DRBG입니다. 공유 세션 티켓은 같은 CWIST 키 재료로 설정하므로
`cwist_https_reload_context()` 뒤에도 티켓이 유효하고, fork된 어느 워커에서든 세션을 재개할 수
있습니다. AES-256-CBC는 db_crypt에 쓰이며 BoringSSL 빌드와 형식이 호환됩니다.

## CWIST_TLS=mbedtls에서 강제로 꺼지는 기능

| 기능 | 이유 | 동작 |
| --- | --- | --- |
| HTTP/3 (`CWIST_HTTP3`) | lsquic에 BoringSSL의 QUIC API가 필요함 | `$(warning)`과 함께 0으로 강제 |
| WebTransport | HTTP/3 위에서 동작함 | `none`으로 강제 |
| WebRTC DataChannel (`CWIST_WEBRTC`) | DTLS 스택이 BoringSSL 전용임 | `$(warning)`과 함께 0으로 강제 |

## CWIST_TLS=mbedtls에서 제한되는 기능

| 기능 | 동작 |
| --- | --- |
| JWT EdDSA (Ed25519) | 서명과 검증이 런타임에 실패합니다. HS256과 ES256은 동작합니다 (mbedTLS 3.6에는 Ed25519가 없음) |
| 세션 재개 카운터 | `cwist_https_tls_handshakes_resumed_total()`이 0으로 유지됩니다 (mbedTLS에는 연결별 공개 플래그가 없음) |
| AIA 중간 인증서 자동 로드 (`tls_chain.c`) | 아무 동작도 하지 않습니다. 중간 인증서가 이미 들어 있는 PEM을 제공하세요 |
| ECH (`cwist_app_use_ech`) | `CWIST_FAILURE`로 실패합니다. BoringSSL 빌드에서도 마찬가지입니다. 이 호출은 `SSL_OP_ENABLE_ECH`를 정의하는 TLS 라이브러리가 있어야 하는데, 두 백엔드 모두 정의하지 않습니다 |
| 하이브리드 PQC 그룹 (`cwist_app_use_pqc_layer`) | 경고를 출력하고 고전 그룹으로 TLS 1.3을 강제합니다 (mbedTLS 3.6에는 X25519MLKEM768이 없음) |

## 임베디드 번들

`make CWIST_TLS=mbedtls CWIST_HTTP3=0 fat-dist`는 `dist/cwist-fat/include/openssl/`을 BoringSSL의 헤더가
아니라 이 계층의 shim으로 채웁니다. mbedTLS를 직접 쓸 수 있도록 `mbedtls/`와 `psa/`도 함께 넣습니다.
그래서 BoringSSL 번들로 빌드되는 앱 소스는 수정 없이 mbedTLS 번들로도 빌드됩니다.
