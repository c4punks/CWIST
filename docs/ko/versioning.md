# 릴리스 코드네임 순서 규격

CWIST LTS 릴리스의 코드네임은 상태 식별자입니다. 코드네임에는 아무 의미도, 메이저나 마이너 같은
등급도 담겨 있지 않으며, 알파벳의 **꼬리 진입 순차 전파(tail-in sequential propagation)** 규칙만
따릅니다.

---

## 1. 원칙

- 코드네임은 ASCII 대문자로 이루어집니다.
- 새 글자는 항상 **맨 오른쪽(꼬리)** 자리로 들어옵니다.
- 그다음 릴리스마다 새 글자가 왼쪽으로 한 자리씩 밀고 들어갑니다. 모든 자리가 그 글자로 채워지면
  다음 글자로 넘어갑니다.
- 어느 자리에도 기능적 의미나 버전 가중치는 없습니다.

---

## 2. 두 글자 순서(기본)

$$\text{AA} \rightarrow \text{AB} \rightarrow \text{BA} \rightarrow \text{BB} \rightarrow \text{BC} \rightarrow \text{CB} \rightarrow \text{CC} \rightarrow \text{CD} \rightarrow \dots$$

1. `AA`
2. `AB`(`B`가 꼬리로 진입)
3. `BA`(`B`가 왼쪽으로 전파)
4. `BB`(`B` 완료)
5. `BC`(`C`가 꼬리로 진입)
6. `CB`(`C`가 왼쪽으로 전파)
7. `CC`(`C` 완료)

---

## 3. 세 글자 확장

코드네임은 두 글자 순서를 모두 소진했을 때만 세 글자로 확장합니다. 세 글자 코드네임도 두 글자일 때와
같은 방식으로 늘어납니다. 새 글자는 항상 꼬리(맨 오른쪽 자리)로 들어오고, 모든 자리를 채울 때까지
릴리스마다 왼쪽으로 한 자리씩 전파됩니다. 그런 다음 다음 글자가 꼬리로 들어옵니다.

$$\text{AAA} \rightarrow \text{AAB} \rightarrow \text{ABB} \rightarrow \text{BBB} \rightarrow \text{BBC} \rightarrow \text{BCC} \rightarrow \text{CCC} \rightarrow \dots$$

1. `AAA`
2. `AAB`(`B`가 꼬리로 진입)
3. `ABB`(`B`가 왼쪽으로 전파)
4. `BBB`(`B` 완료)
5. `BBC`(`C`가 꼬리로 진입)
6. `BCC`(`C`가 왼쪽으로 전파)
7. `CCC`(`C` 완료)

---

## 4. 표기

코드네임은 빌드 바이너리와 CLI 출력에서 릴리스 식별자 옆에 함께 표시합니다.

```sh
$ cwist --version
cwist 4.0.0-LTS (AA)
```

---

## 5. API 안정성 게이트(v4 LTS부터)

코드네임과는 별개로, v4부터 기존 공개 API는 바뀌지 않습니다(ROADMAP.md "API stability from v4.0").
CI는 `scripts/ci/check_api_baseline.py`로 이를 검사합니다.

- `docs/api/v4.0-api-baseline.txt`는 공개 헤더를 기록합니다. 기록 대상은 이름, 파라미터 이름을 뺀 함수
  시그니처, struct와 union, enum의 레이아웃입니다.
- 헤더가 이 파일과 일치하지 않으면 CI가 실패합니다. 의도한 변경이라면 `make api-baseline`으로 파일을
  다시 생성해서 같은 PR에 커밋하세요.
- LTS 태그 `v4`가 생긴 뒤에는, 그 태그의 베이스라인에서 보장한 항목이 제거되거나 바뀌면 베이스라인을
  다시 생성했더라도 CI가 실패합니다. 새 API는 통과하며, 실험적(WebTransport) 섹션은 검사하지
  않습니다.

---

## 6. 메이저 버전의 첫 번호 매기기

메이저 버전 라인이 처음 열리면, 즉 메이저 번호가 올라가면 그 라인의 릴리스에는 `v1`부터 순서대로
이름을 붙입니다. `v1 → v2 → v3 → v4 → …` 순서입니다. 카운터는 항상 1에서 시작하며 번호를 건너뛰지
않습니다.

이 규칙은 새 메이저 라인마다 독립적으로 적용합니다. 다음 메이저의 첫 번호는 이전 라인이 어디까지
셌든 상관없이 다시 `v1`에서 시작합니다. 이전 라인의 카운터를 이어받지 마세요. 편집기나 자동 완성이
제안했다는 이유로 `.0` 형식의 이름 같은 것으로 건너뛰지도 마세요.
