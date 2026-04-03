# Role Ducking Requirements

## 개요

`module-role-ducking`은 PipeWire context 안에서 로드되는 모듈로, 특정 media role을 가진 노드의 볼륨을 프로그래매틱하게 오리기(ducking)하는 기능을 제공한다. 핸들(handle) 기반 API를 통해 여러 요청자가 독립적으로 ducking을 제어할 수 있다.

---

## 1. 모듈 구조

### REQ-MOD-1: 로드 방식
- PipeWire 모듈(`libpipewire-module-role-ducking`)로 빌드되며, `pw_context_load_module()`으로 로드한다.
- 모듈이 로드된 후 `pw_duck_manager_from_module(module)`으로 매니저 포인터를 얻는다.

### REQ-MOD-2: 노드 자동 추적
- 모듈은 context의 global_added 이벤트를 구독한다.
- `PW_KEY_MEDIA_ROLE` 속성이 duck 대상 role과 일치하는 노드가 등록되면 자동으로 추적 목록에 추가된다.
- 노드가 파괴될 때 추적 목록에서 자동으로 제거된다.

### REQ-MOD-3: 볼륨 저장
- 노드가 추적 목록에 추가될 때 현재 `SPA_PROP_volume` 값을 `saved_volume`으로 저장한다.
- ducking 중 실제 적용 볼륨은 `saved_volume * level`이다.

---

## 2. API

### REQ-API-1: 핸들 생성/소멸

```c
struct pw_duck_handle *pw_duck_manager_create_handle(struct pw_duck_manager *mgr);
void pw_duck_handle_destroy(struct pw_duck_handle *handle);
```

- 핸들은 독립적인 duck 요청자 단위이다.
- `destroy` 시 해당 핸들의 모든 duck 기여가 즉시 취소되고 볼륨이 복원된다.

### REQ-API-2: Duck

```c
int pw_duck_handle_duck(struct pw_duck_handle *handle,
                        const char *target_role, float level, uint32_t duration_ms);
```

- `level`: 목표 볼륨 비율 (0.0 ~ 1.0)
- `duration_ms`: 램프(ramp) 시간 (0이면 즉시 적용, 최대 5000ms)
- 성공 시 0 반환; 실패 시 음수 errno 반환

### REQ-API-3: Unduck

```c
int pw_duck_handle_unduck(struct pw_duck_handle *handle,
                          const char *target_role, uint32_t duration_ms);
```

- `duration_ms`: 볼륨 복원 램프 시간 (0이면 즉시 복원)
- 다른 핸들이 여전히 duck 중이라면 해당 핸들의 기여만 제거되고 볼륨은 나머지 핸들의 유효 레벨로 수렴한다.

### REQ-API-4: 상태/레벨 조회

```c
enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr, const char *target_role);
float              pw_duck_manager_get_level(struct pw_duck_manager *mgr, const char *target_role);
```

- `get_level()`은 ramp 진행 중에도 현재 시각에 맞게 보간된 레벨을 반환한다.
- `get_state()`는 role 전체(모든 핸들의 합산)의 상태를 반환한다.

---

## 3. 상태 머신

### REQ-SM-1: 상태 정의

| 상태 | 의미 |
|------|------|
| `UNDUCKED` | 볼륨 정상 (1.0) |
| `DUCKING` | 목표 레벨로 내려가는 ramp 진행 중 |
| `DUCKED` | 목표 레벨에 도달하여 유지 중 |
| `UNDUCKING` | 정상 볼륨으로 복원 ramp 진행 중 |

### REQ-SM-2: 전환 규칙

```
UNDUCKED  → DUCKING   : duck(duration > 0) 호출
UNDUCKED  → DUCKED    : duck(duration == 0) 호출
DUCKING   → DUCKED    : ramp 완료 (duration 경과)
DUCKED    → UNDUCKING : unduck(duration > 0) 호출
DUCKED    → UNDUCKED  : unduck(duration == 0) 호출, 또는 마지막 핸들 제거
UNDUCKING → UNDUCKED  : ramp 완료 (duration 경과)
UNDUCKING → DUCKED    : 다른 핸들이 여전히 duck 중일 때 unduck ramp 완료
```

---

## 4. 멀티 핸들 동시성 규칙

### REQ-MULTI-1: 유효 레벨 (effective level)
- 동시에 여러 핸들이 duck 중일 때 실제 적용 볼륨은 **모든 DUCKING/DUCKED 핸들 중 최솟값(min)** 이다.

### REQ-MULTI-2: DUCKING 중 재요청 거부
- 동일 핸들이 이미 DUCKING 상태인 동안 새로운 duck 요청은 `-EBUSY`로 거부된다.

### REQ-MULTI-3: DUCKED 상태에서 더 공격적인 재요청 허용
- 동일 핸들이 DUCKED 상태일 때, 현재 레벨보다 **낮은(더 공격적인)** 레벨로 다시 duck 요청하면 기존 기여를 교체하고 새 ramp를 시작한다.
- 현재 레벨 이상의 요청은 `-EBUSY`로 거부된다.

### REQ-MULTI-4: UNDUCKING 중 duck 거부
- role 전체가 UNDUCKING 상태일 때, **다른 핸들**이 duck 요청을 하면 `-EBUSY`로 거부된다.
- 단, 이미 UNDUCKING 중인 **동일 핸들**이 현재 레벨보다 낮은 레벨로 duck 요청하면 unduck을 중단하고 새 duck ramp를 시작한다.

### REQ-MULTI-5: DUCKING 중 unduck 거부
- role 전체가 DUCKING 상태일 때 unduck 요청은 `-EBUSY`로 거부된다.

### REQ-MULTI-6: 핸들 독립 완료
- 각 핸들의 duck/unduck 완료(complete)는 **해당 핸들의 요청 시각 + duration** 기준으로 독립적으로 판단된다.
- 예: H1(3000ms), H2(500ms)가 1초 간격으로 시작하면, H2 complete이 H1보다 먼저 발생한다.

---

## 5. 볼륨 Ramp

### REQ-RAMP-1: 구현 방식
- 볼륨 ramp는 `SPA_PROP_volumeRampTime` + `SPA_PROP_volumeRampStepSamples=1`을 audioconvert에 전달하여 수행한다.
- 모듈 내부에서는 `RAMP_INTERVAL_MS=10ms` 타이머로 `current_level`을 추적하며 ramp 완료를 감지한다.

### REQ-RAMP-2: 보간
- ramp 진행 중 `get_level()`은 `ramp_from + t * (ramp_to - ramp_from)` 선형 보간 값을 반환한다 (t = elapsed / duration, 0~1 클램프).

### REQ-RAMP-3: 최대 duration
- duck/unduck 모두 `duration_ms` 최대값은 `MAX_DURATION_MS = 5000ms`이다. 초과 시 `-EINVAL` 반환.

### REQ-RAMP-4: 즉시 적용
- `duration_ms == 0`이면 ramp 없이 즉시 목표 볼륨을 적용하고 상태는 바로 DUCKED/UNDUCKED로 전환된다.

---

## 6. 핸들 소멸 시 동작

### REQ-DESTROY-1: 즉시 기여 취소
- `pw_duck_handle_destroy()` 호출 시 해당 핸들의 모든 role 기여가 ramp 없이 즉시 취소된다.
- 다른 핸들이 없으면 볼륨이 1.0으로 즉시 복원된다.
- 다른 핸들이 남아 있으면 나머지 핸들의 유효 레벨로 즉시 재적용된다.

---

## 7. 제한사항 및 상수

| 상수 | 값 | 의미 |
|------|-----|------|
| `MAX_DURATION_MS` | 5000 | 최대 ramp 시간 (ms) |
| `RAMP_INTERVAL_MS` | 10 | 내부 ramp 타이머 주기 (ms) |
| `MAX_CHANNELS` | 64 | 최대 채널 수 (내부 제한) |

---

## 8. 도구

| 도구 | 설명 |
|------|------|
| `pw-duck-demo` | 자동 시나리오 (t=2s duck 20%, t=5s unduck) |
| `pw-duck-interactive` | 키보드 인터랙티브 데모 (H1: `d`/`u`, H2: `D`/`U`) |
| `pw-duck-waveform` | 볼륨 변화 파형 시각화 |
