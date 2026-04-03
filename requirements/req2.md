# REQ-2: Handle-Based Duck API with Multi-Handle Concurrency

> **Status**: 구현 완료, 전체 테스트 통과.
> **Commits**:
> - `05d849656` ducking: add REQ-2 handle-based API requirements and tests
> - `b3499f58c` ducking: implement module-role-ducking with handle-based API (REQ-1 + REQ-2)
> - `5123a04c8` ducking: fix use-after-free when node destroyed before handle

---

## 개요

REQ-1의 단일 manager API를 handle 기반으로 확장한다.
복수의 caller가 독립적인 handle을 통해 ducking을 요청할 수 있으며, 동시 요청 충돌 규칙을 정의한다.

---

## 런타임 API

```c
/* Handle 생성/해제 */
struct pw_duck_handle *pw_duck_manager_create_handle(struct pw_duck_manager *mgr);
void                   pw_duck_handle_destroy(struct pw_duck_handle *handle);

/* Handle을 통한 duck/unduck */
int pw_duck_handle_duck(struct pw_duck_handle *handle,
                        const char *target_role,
                        float level,          // 0.0 ~ 1.0
                        uint32_t duration_ms); // 0 ~ 5000

int pw_duck_handle_unduck(struct pw_duck_handle *handle,
                          const char *target_role,
                          uint32_t duration_ms);

/* Handle별 state 조회 */
enum pw_duck_state pw_duck_handle_get_state(struct pw_duck_handle *handle,
                                            const char *target_role);

/* Manager 전체 시스템 state 조회 (role 단위) */
enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr,
                                             const char *target_role);
```

---

## Handle 단위 규칙 (REQ-2-1, REQ-2-2)

**REQ-2-1**: handle을 통해 duck/unduck을 요청한다.

**REQ-2-2**: 하나의 handle에서 이미 ducking 또는 unducking이 진행 중일 때 새 요청은 **REJECT** (`-EBUSY`).

```
Handle state: IDLE → DUCKING → DUCKED → UNDUCKING → IDLE
                                                  (unduck 완료 시)

Handle이 DUCKING 중 → 해당 handle에서 duck/unduck 요청 → -EBUSY
Handle이 UNDUCKING 중 → 해당 handle에서 duck/unduck 요청 → -EBUSY
```

---

## 다중 Handle 동시 요청 규칙 (REQ-2-3)

여러 handle이 동시에 같은 role에 duck을 요청할 수 있다.
**시스템 유효 레벨(effective level)** = 모든 활성 handle 중 최솟값 (가장 aggressive).

**A handle이 DUCKING 중일 때 B handle이 duck 요청:**

### REQ-2-3-1: B.level >= A.target (B가 덜 aggressive)

- A가 이미 더 낮은(더 aggressive한) 레벨로 이동 중이므로 B의 요청은 이미 충족됨.
- **즉시 0을 반환** (작업 없음).
- B handle은 DUCKED 상태로 표시되어 이후 unduck 시 재계산에 포함됨.

### REQ-2-3-2: B.level < A.target (B가 더 aggressive)

- A의 현재 ramp가 완료될 때까지 **B 요청을 큐에 대기**.
- A ramp 완료 후 B의 duck 작업 수행.

---

## 방향 충돌 규칙 (REQ-2-4)

여러 handle이 관여하더라도 방향이 반대인 요청은 항상 **REJECT**:

| 시스템 상태       | 새 요청   | 결과         |
|------------------|-----------|--------------|
| DUCKING 진행 중  | unduck    | **REJECT** (-EBUSY) |
| UNDUCKING 진행 중 | duck      | **REJECT** (-EBUSY) (예외: 자신을 취소하는 동일 처리일 때는 즉각 방향을 바꿈) |

> "진행 중"은 어떤 handle이든 DUCKING/UNDUCKING 상태이면 해당됨.
> **버그 수정 (PR #7)**: 다중 핸들에서 특정 `handle` 스스로가 Unducking을 진행 중일 때는 자신의 예전 상태(`was_unducking`)를 추적하여 REQ-2-4 거부를 우회해 올바르게 방향(`Ducking`)을 뒤집고 목표를 향할 수 있도록 버그 수정을 완료했습니다. 

---

## Unduck 시 재계산

unduck을 요청한 handle이 DUCKED 목록에서 제거된 후:

```
new_effective_level = min(all remaining DUCKED handles' levels)

if new_effective_level == INFINITY (no remaining handles):
    → 원래 볼륨으로 복구 (unduck ramp)
else:
    → new_effective_level로 ramp (또는 즉시 적용)
```

---

## 핵심 데이터 구조 변경

```c
struct pw_duck_handle {
    struct spa_list        link;          // mgr->handles 리스트
    struct pw_duck_manager *mgr;

    /* role별 handle 상태 */
    struct spa_list        role_entries;  // struct handle_role_entry 리스트
};

struct handle_role_entry {
    struct spa_list        link;
    char                  *target_role;
    enum pw_duck_state     state;         // IDLE/DUCKING/DUCKED/UNDUCKING
    float                  requested_level;
    uint32_t               requested_duration_ms;
    bool                   pending;       // 큐 대기 중 (REQ-2-3-2)
};

/* duck_ctx에 handle 참조 추가 */
struct duck_ctx {
    /* ... 기존 필드 ... */
    struct spa_list        active_handles;   // DUCKED 상태 handle_role_entry 리스트
    struct spa_list        pending_handles;  // 대기 중 handle_role_entry (REQ-2-3-2)
};
```

---

## State 전이 요약

```
[Handle A]  duck(0.5, 500ms)
  → duck_ctx: DUCKING, target=0.5, A.state=DUCKING

[Handle B]  duck(0.7, 0)   // B.level(0.7) >= A.target(0.5)  → REQ-2-3-1
  → B immediately DUCKED, 0 반환, no work

[Handle B]  duck(0.3, 0)   // B.level(0.3) < A.target(0.5)   → REQ-2-3-2
  → B queued (pending), 0 반환 (or -EAGAIN?)

[A ramp 완료] duck_ctx: DUCKED, level=0.5
  → B.pending 처리: duck_ctx: DUCKING, target=0.3

[Handle A]  unduck(0)      // duck_ctx가 DUCKING 중 → REQ-2-4
  → REJECT (-EBUSY)
```

---

## 테스트 케이스 (추가/변경)

기존 REQ-1 테스트는 모두 단일 handle로 래핑하여 유지.

신규:

16. `role_ducking_handle_create_destroy` — handle 생성/해제
17. `role_ducking_handle_busy_rejects` — handle이 DUCKING 중 재요청 → -EBUSY
18. `role_ducking_multi_handle_less_aggressive_noop` — REQ-2-3-1: B.level >= A.target → 0, no ramp
19. `role_ducking_multi_handle_more_aggressive_queued` — REQ-2-3-2: B.level < A.target → queued, processed after A
20. `role_ducking_multi_handle_unduck_during_ducking_rejected` — REQ-2-4: DUCKING 중 unduck → -EBUSY
21. `role_ducking_multi_handle_duck_during_unducking_rejected` — REQ-2-4: UNDUCKING 중 duck → -EBUSY
22. `role_ducking_multi_handle_unduck_recalculates_level` — unduck 후 remaining handle level로 재계산

---

## 미결 사항

- REQ-2-3-2에서 B가 대기 중일 때 반환 코드: `0` (accepted, pending) vs `-EAGAIN` (retry)
- Notify API: handle별 완료 이벤트 전달 방식
- 공개 헤더 위치

---

## 관련 파일

| 파일 | 용도 |
|------|------|
| `requirements/req1.md` | 이전 단일 manager API |
| `test/test-role-ducking.c` | 전체 테스트 |
| `src/modules/module-role-ducking.c` | 구현 (예정) |
