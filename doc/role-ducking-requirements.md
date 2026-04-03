# Role Ducking Requirements

## 개요

`module-role-ducking`은 PipeWire context 안에서 로드되는 모듈로, 특정 media role을 가진 노드의 볼륨을 프로그래매틱하게 ducking하는 기능을 제공한다.

핸들(handle) 기반 API를 통해 여러 요청자가 독립적으로 duck/unduck을 요청하고, 각 role마다 하나의 FIFO 요청 대기열을 통해 순차적으로 처리된다.

---

## 1. 모듈 구조

### REQ-MOD-1: 로드 방식
- PipeWire 모듈(`libpipewire-module-role-ducking`)로 빌드되며, `pw_context_load_module()`으로 로드한다.
- 로드 후 `pw_duck_manager_from_module(module)`으로 매니저 포인터를 얻는다.

### REQ-MOD-2: 노드 자동 추적
- 모듈은 context의 `global_added` 이벤트를 구독한다.
- `PW_KEY_MEDIA_ROLE` 속성이 duck 대상 role과 일치하는 노드가 등록되면 자동으로 추적 목록에 추가된다.
- 노드가 파괴될 때 추적 목록에서 자동으로 제거된다.
- 이미 duck 상태인 role에 노드가 늦게 등록되면 즉시 현재 레벨이 적용된다.

### REQ-MOD-3: 볼륨 저장
- 노드가 추적 목록에 추가될 때 현재 `SPA_PROP_volume` 값을 `saved_volume`으로 저장한다.
- 실제 적용 볼륨은 `saved_volume * effective_level`이다.

---

## 2. API

### REQ-API-1: 핸들 생성/소멸

```c
struct pw_duck_handle *pw_duck_manager_create_handle(
    struct pw_duck_manager *mgr,
    pw_duck_complete_fn complete_fn,
    void *complete_data);

void pw_duck_handle_destroy(struct pw_duck_handle *handle);
```

- 핸들은 독립적인 duck 요청자 단위이다.
- `complete_fn`은 각 duck/unduck 요청이 완료될 때마다 main loop 스레드에서 호출된다. NULL 허용.
- `destroy` 시 해당 핸들의 queued/active/committed 기여가 즉시 취소되고 볼륨이 복원된다.

### REQ-API-2: Complete Callback

```c
typedef void (*pw_duck_complete_fn)(
    void *data,
    struct pw_duck_handle *handle,
    const char *target_role,
    bool is_duck);
```

- duck 요청이 완료되면 `is_duck = true`로 호출된다.
- unduck 요청이 완료되면 `is_duck = false`로 호출된다.
- ramp가 있는 경우 ramp 완료 후, ramp가 없는 경우 즉시 호출된다.
- 대상 노드가 없는 경우에도 항상 호출된다.

### REQ-API-3: Duck

```c
int pw_duck_handle_duck(struct pw_duck_handle *handle,
                        const char *target_role,
                        float level,
                        uint32_t duration_ms);
```

- `level`: 목표 볼륨 비율 (0.0 ~ 1.0). 범위 초과 시 `-EINVAL`.
- `duration_ms`: ramp 시간. 최대 `MAX_DURATION_MS = 5000ms`. 초과 시 `-EINVAL`.
- 요청은 해당 role의 FIFO 대기열에 추가되어 순번이 오면 처리된다.

### REQ-API-4: Unduck

```c
int pw_duck_handle_unduck(struct pw_duck_handle *handle,
                          const char *target_role,
                          uint32_t duration_ms);
```

- `duration_ms`: 볼륨 복원 ramp 시간. 최대 5000ms.
- 요청은 해당 role의 FIFO 대기열에 추가된다.

### REQ-API-5: 상태/레벨 조회

```c
enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr,
                                             const char *target_role);
float              pw_duck_manager_get_level(struct pw_duck_manager *mgr,
                                             const char *target_role);
enum pw_duck_state pw_duck_handle_get_state(struct pw_duck_handle *handle,
                                            const char *target_role);
```

- `get_level()`은 ramp 진행 중에도 현재 시각에 보간된 값을 반환한다.
- `get_state()` (manager)는 role 전체의 상태를 반환한다.
- `get_state()` (handle)는 해당 핸들 단독의 상태를 반환한다.

---

## 3. 요청 대기열 (Queue)

### REQ-QUEUE-1: FIFO 순서 보장
- 각 role마다 하나의 FIFO 요청 대기열이 있다.
- 어떤 핸들의 요청이든 동일한 대기열에 순서대로 추가된다.
- 현재 처리 중인 요청이 완료(complete callback 호출)된 후에야 다음 요청이 시작된다.

### REQ-QUEUE-2: 대상 노드 없음 → 즉시 complete
- 대기열에서 꺼낸 요청을 처리할 때 해당 role의 노드가 하나도 없으면, ramp 없이 즉시 complete callback을 호출하고 다음 요청으로 넘어간다.

---

## 4. Duck 처리 규칙

순번이 온 duck 요청을 처리할 때:

### REQ-DUCK-1: 즉시 완료 조건
- `requested_level >= current_level` (요청이 현재보다 덜 공격적) **또는**
- `duration_ms == 0`

이 경우 ramp 없이 해당 핸들의 committed 레벨을 갱신하고 즉시 complete callback을 호출한다.

### REQ-DUCK-2: Ramp 조건
- `requested_level < current_level` **이고** `duration_ms > 0`

이 경우 `current_level`에서 새로운 `effective_level`까지 `duration_ms` 동안 ramp 후 complete callback을 호출한다.

### REQ-DUCK-3: Effective level
- 동시에 committed된 여러 핸들의 레벨 중 **최솟값(min)** 이 실제 적용 볼륨이다.

---

## 5. Unduck 처리 규칙

순번이 온 unduck 요청을 처리할 때:

### REQ-UNDUCK-1: 즉시 완료 조건 (non-minimum)
- 해당 핸들이 현재 **minimum contributor가 아닌** 경우 **또는**
- `duration_ms == 0`

이 경우 ramp 없이 해당 핸들의 committed 항목을 제거하고 즉시 complete callback을 호출한다. 나머지 핸들의 effective level이 볼륨에 적용된다.

### REQ-UNDUCK-2: Ramp 조건 (minimum)
- 해당 핸들이 **minimum contributor** 이고 `duration_ms > 0`

이 경우 현재 레벨에서 다음 minimum (또는 1.0)까지 `duration_ms` 동안 ramp 후 complete callback을 호출한다.

### REQ-UNDUCK-3: 다음 레벨 계산
- unduck 후 남은 committed 핸들들의 minimum이 새 볼륨이 된다.
- 남은 핸들이 없으면 `1.0` (초기 볼륨)으로 복원된다.

---

## 6. 상태 머신

### REQ-SM-1: 상태 정의

| 상태 | 의미 |
|------|------|
| `UNDUCKED` | committed 핸들 없음, 볼륨 1.0 |
| `DUCKING` | duck ramp 진행 중 |
| `DUCKED` | duck committed, 유지 중 |
| `UNDUCKING` | unduck ramp 진행 중 |

### REQ-SM-2: 전환 규칙

```
UNDUCKED  → DUCKING   : duck(duration > 0, level < 1.0) 처리 시작
UNDUCKED  → DUCKED    : duck(즉시) 처리 완료
DUCKING   → DUCKED    : ramp 완료
DUCKED    → UNDUCKING : unduck(duration > 0, was minimum) 처리 시작
DUCKED    → DUCKED    : unduck(non-minimum) 즉시 완료, 다른 핸들이 유지
DUCKED    → UNDUCKED  : 마지막 핸들 unduck(즉시) 완료
UNDUCKING → UNDUCKED  : ramp 완료 후 committed 핸들 없음
UNDUCKING → DUCKED    : ramp 완료 후 다른 핸들이 여전히 committed
```

---

## 7. 핸들 소멸 시 동작

### REQ-DESTROY-1: 즉시 기여 취소
- `pw_duck_handle_destroy()` 호출 시:
  1. 해당 핸들의 queued 요청이 모두 제거된다.
  2. 해당 핸들이 active(ramp 중)이면 ramp가 즉시 중단된다.
  3. committed 항목이 제거되고 effective level이 재계산된다.
  4. 남은 핸들이 없으면 볼륨이 1.0으로 즉시 복원된다.
  5. 남은 핸들이 있으면 그 중 minimum으로 즉시 재적용된다.
  6. 다음 queued 요청 처리가 재개된다.
- complete callback은 소멸 시 **호출되지 않는다**.

---

## 8. 볼륨 Ramp

### REQ-RAMP-1: 구현 방식
- 볼륨 ramp는 `SPA_PROP_volumeRampTime` + `SPA_PROP_volumeRampStepSamples=1`을 audioconvert에 전달하여 수행한다.
- 모듈 내부에서는 `RAMP_INTERVAL_MS=10ms` 타이머로 `current_level`을 추적하고, 별도의 one-shot `completion_timer`로 complete 시점을 감지한다.

### REQ-RAMP-2: 보간
- ramp 진행 중 `get_level()`은 `ramp_from + t * (ramp_to - ramp_from)` 선형 보간 값을 반환한다 (t = elapsed / duration, 0~1 클램프).

### REQ-RAMP-3: 제한
- `duration_ms` 최대값은 `MAX_DURATION_MS = 5000ms`이다. 초과 시 `-EINVAL`.

---

## 9. 제한사항 및 상수

| 상수 | 값 | 의미 |
|------|-----|------|
| `MAX_DURATION_MS` | 5000 | 최대 ramp 시간 (ms) |
| `RAMP_INTERVAL_MS` | 10 | 내부 ramp 추적 타이머 주기 (ms) |

---

## 10. 도구

| 도구 | 설명 |
|------|------|
| `pw-duck-demo` | 자동 시나리오 (t=2s duck 20%, t=5s unduck) |
| `pw-duck-interactive` | 키보드 인터랙티브 데모 (H1: `d`/`u`, H2: `D`/`U`, complete 시 elapsed 출력) |
| `pw-duck-waveform` | 볼륨 변화 파형 시각화 및 WAV 파일 저장 |

---

## 11. 테스트

`test/test-role-ducking.c` — 22개 테스트 케이스:

| 그룹 | 케이스 |
|------|--------|
| 기본 단일 핸들 | 모듈 로드, 초기 상태, duck 볼륨 감소, unduck 복원, 즉시/timed 상태 전환, 노드 없음, 늦은 노드 등록, 독립 role, 잘못된 인자 |
| Complete callback | 즉시 duck, 노드 없음, timed ramp 후 |
| 큐 순서 | 순차 duck, 높은 레벨 즉시 완료, duck→unduck 큐잉 |
| Unduck min/non-min | non-minimum 즉시 완료, minimum ramp to next |
| 멀티 핸들 | 핸들 생성/소멸, 큐 순서, unduck effective level 재계산, 핸들 destroy 볼륨 복원 |
