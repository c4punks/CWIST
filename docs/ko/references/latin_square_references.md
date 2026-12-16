# 라틴방진 참고 문헌

이 문서는 `src/core/design/latin_square.c`가 무엇을 계산하는지, 어떤 표준 결과에 기대는지, 코드에
들어 있는 역사적 표 하나가 어디서 왔는지를 기록합니다. 소스 주석은 계산부터 설명하며, 역사적 이름은
이 문서를 가리키는 출처 표시 메모에만 나옵니다.
[discussion #705](https://github.com/c4punks/CWIST/discussions/705)를 참고하세요. 역사 문헌은 로마자로
표기한 제목으로 인용합니다.

---

## 1. 정의

- 차수 n의 **라틴방진**은 n개 기호로 채운 n x n 배열로, 모든 행과 모든 열에
  각 기호가 정확히 한 번씩 나옵니다.
- 차수 n의 두 라틴방진 A, B에서 n^2개의 순서쌍 (A[r][c], B[r][c])이
  모두 다르면 두 방진은 **직교**합니다. 어느 두 개를 골라도 직교하는 방진의
  집합을 **서로 직교하는 라틴방진(MOLS)**이라 합니다. 차수 n의 MOLS는 최대
  n - 1개입니다.
- **직교배열** OA(N, k, s, t)는 s개 수준으로 채운 N x k 배열로, 어떤 N x t
  부분배열에도 수준의 t-튜플이 모두 같은 횟수만큼 나옵니다. 차수 n의 MOLS
  k개로 OA(n^2, k + 2, n, 2)를 만들 수 있습니다. 칸 (r, c)에 해당하는 실행(run)은
  (r, c, L_1[r][c], ..., L_k[r][c])입니다. 강도 2 배열에서는 어느 두 인자를
  골라도 수준 쌍이 모두 정확히 한 번씩 나옵니다.

**참고 문헌:** C. J. Colbourn and J. H. Dinitz (eds.), *Handbook of
Combinatorial Designs*, 2nd ed., Chapman & Hall/CRC, 2007(라틴방진, MOLS, 직교배열을 다루는 장).
A. S. Hedayat, N. J. A. Sloane and J. Stufken, *Orthogonal Arrays: Theory and
Applications*, Springer, 1999.

---

## 2. 코드에서 쓰는 구성법

### 2.1 유한체(소수 거듭제곱)

체 GF(q)에서 a != 0인 방진 L_a(r, c) = a*r + c는 차수 q의 MOLS q - 1개를 이룹니다.
c를 더하는 것이 전단사이므로 행이 순열이 되고, 0이 아닌 a를 곱하는 것이
전단사이므로 열이 순열이 됩니다. a != b인 두 방진은 (a - b)*r이 전단사이므로
직교합니다.

- q = p(소수): mod p 연산.
- q = 2^e, e = 1..31: 차수 e의 고정된 기약다항식을 법으로 하는 GF(2) 위
  다항식 연산. 차수 8은 AES 다항식 x^8 + x^4 + x^3 + x + 1입니다. 표의 모든
  다항식은 `tests/test_latin_square.c`에서 Rabin 기약성 판정으로 검사합니다.

**참고 문헌:** R. C. Bose, "On the application of the properties of Galois fields
to the problem of construction of hyper-Graeco-Latin squares", *Sankhya* 3
(1938), 323-338. M. O. Rabin, "Probabilistic algorithms in finite fields",
*SIAM Journal on Computing* 9(2) (1980), 273-280.

### 2.2 홀수 소수 거듭제곱 p^e, e >= 2

코드는 소수 차수 규칙을 p진법 자릿수마다 적용합니다. 다시 말해 차수 p 족(family) e개의 직접곱을
취합니다. 이렇게 하면 MOLS가 p - 1개 나오며, 온전한 GF(p^e)로 얻을 수 있는 p^e - 1개보다 적습니다.
모듈은 더 많다고 주장하지 않고 이 작은 개수를 보고합니다. 차수 9는 그 대신 3절의 역사적 표를 쓰며,
이 표에도 방진이 두 개 들어 있습니다.

### 2.3 합성수 차수: MacNeish 곱

n = n_1 * n_2이고 각 차수의 MOLS가 k개씩 있으면, 그 직접곱은 차수 n의 MOLS k개가 됩니다. 따라서 n을
소수 거듭제곱 q_i의 곱으로 나타내면 코드는 방진 min(q_i - 1)개를 제공합니다. 2.2절에 해당하는 인수는
p - 1로 계산합니다.

**참고 문헌:** H. F. MacNeish, "Euler squares", *Annals of Mathematics* 23(3)
(1922), 221-227.

### 2.4 코드가 만들지 않는 것

n = 2 mod 4인 차수는 인수 2가 하나뿐이므로 곱으로는 방진이 하나만 나옵니다. 직교쌍은 2와 6을 뺀 모든
차수에 존재하지만, n = 2 mod 4일 때의 구성법은 곱 구성이 아니며 이 모듈은 구현하지 않습니다. 이
차수에서 `cwist_latin_family_create(n, 2)`는 직교성이 없는 족을 내놓지 않고 `NULL`을 반환합니다.

**참고 문헌:** L. Euler, "Recherches sur une nouvelle espece de quarres magiques",
1782(n = 2 mod 4에서는 쌍이 없다고 추측). G. Tarry, 1900(차수 6의 쌍은
없음). R. C. Bose, S. S. Shrikhande and E. T. Parker, "Further results on the
construction of mutually orthogonal Latin squares and the falsity of Euler's
conjecture", *Canadian Journal of Mathematics* 12 (1960), 189-203(2와 6을
뺀 모든 n에 쌍이 존재).

---

## 3. 역사적 표: Gusuryak의 차수 9 쌍

**코드에서 쓰는 것:** `k_choi9_a`와 `k_choi9_b`. 차수 9의 직교 라틴방진 쌍을
인쇄된 그대로(기호 1-9) 저장한 것이며, 2.3절의 곱에서 차수 9 인수로 씁니다.

**출처:** **Choi Seok-jeong (1646-1715)**, *Gusuryak*, c. 1700에 실린 그림
*Gugu mosu byeongung yangdo*. 각 칸은 쌍 (a, b)이고, a 성분과 b 성분이 각각
라틴방진을 이루며 81개 쌍이 모두 다릅니다. 지금까지 알려진 가장 오래된 차수 9 직교쌍이며,
Euler의 1782년 연구보다 약 80년 앞섭니다.

함께 실린 그림 *Gugu mosu byeongung eumdo*는 쓰지 **않습니다**. 81개 쌍이
모두 다르고 3 x 3 블록마다 각 좌표에 1-9가 들어 있지만, 행과 열이
순열이 아니므로 라틴방진 쌍이 아닙니다.

`tests/test_latin_square.c`는 저장된 표가 라틴방진이고 서로 직교하는지 검사합니다. 따라서 옮겨 적다가
생긴 오류는 보장을 모르는 사이에 약하게 만들지 않고 테스트 실패로 드러납니다.

---

## 4. CWIST에서의 쓰임: 테스트에서 런타임 설정값 쌍 커버하기

**코드가 하는 일:** `tests/test_bdr_privacy.c`는 GF(4) 위 차수 4의 MOLS 3개로
만든 OA(16, 5, 4, 2)의 실행마다 서버를 한 번씩 띄웁니다. 다섯 인자는 서로 다른
서빙 경로를 고르는 런타임 설정값인 `CWIST_C1M_MODE`, 최대 64까지의
`CWIST_WORKER_THREADS`, `CWIST_REACTOR_BACKEND`, `CWIST_HTTP_BATCH`,
`CWIST_RX_URING`입니다. 값이 두 개뿐인 설정값은 네 수준에 걸쳐 값을 반복하며, 이렇게 해도 모든
값 쌍이 커버됩니다. 따라서 설정값 두 개의 모든 조합이 적어도 한 번의 실행에서 만나며, 전체
조합인 4^5 = 1024번이 아니라 16번의 실행으로 충분합니다.

**이유:** 어떤 서빙 경로에는 있고 다른 경로에는 없는 보안 검사는 특정한 설정
쌍이 만날 때만 드러납니다. 이슈 #706이 그런 경우였습니다. 호출자마다 달라야 하는 응답이
classic 경로에서만 캐시를 거쳐 유출되었습니다. 수정 전 트리에서는 classic 실행 8개가
실패하고 C1M 실행 8개는 통과합니다.

**참고 문헌:** R. Mandl, "Orthogonal Latin squares: an application of experiment
design to compiler testing", *Communications of the ACM* 28(10) (1985),
1054-1058.
