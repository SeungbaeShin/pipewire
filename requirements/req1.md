# REQ-1: Role-Based Audio Ducking — Single-Manager API

> **Status**: 구현 완료, 전체 테스트 통과.
> **Commits**:
> - `05d849656` ducking: add REQ-2 handle-based API requirements and tests (req1 문서화)
> - `b3499f58c` ducking: implement module-role-ducking with handle-based API (REQ-1 + REQ-2)
> - `5123a04c8` ducking: fix use-after-free when node destroyed before handle

---

## 개요

PipeWire에 role 기반 audio ducking이 없음. 런타임 API를 통해 특정 role의 스트림 볼륨을
duration 기반 ramping으로 줄이고 복구하는 기능.

클라이언트(또는 다른 모듈)가 명시적으로 duck/unduck을 호출함.
트리거는 자동(node state 감지)이 아니라 API 호출로 구동.

---

## 런타임 API

```c
// duck 요청: target_role 스트림들을 level까지 duration_ms 동안 ramping
// 반환: 0=accept, -EBUSY=reject, -EINVAL=파라미터 오류
int pw_duck_manager_duck(struct pw_duck_manager *mgr,
                         const char *target_role,
                         float level,          // 0.0 ~ 1.0
                         uint32_t duration_ms); // 0 ~ 5000

// unduck 요청: target_role 스트림들을 원래 볼륨으로 duration_ms 동안 복구
int pw_duck_manager_unduck(struct pw_duck_manager *mgr,
                           const char *target_role,
                           uint32_t duration_ms);

// 현재 state 조회
enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr,
                                              const char *target_role);

// 모듈에서 manager 획득
struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module);
```

---

## State Machine (role별)

```
UNDUCKED ──duck(level, duration)──▶ DUCKING ──ramp 완료──▶ DUCKED
             duration==0 → 즉시                              │
                                                             │unduck(duration)
                                                             ▼
UNDUCKED ◀──ramp 완료────────────── UNDUCKING ◀─────────────┘
```

### Reject / Accept 규칙

| 현재 State | 새 요청        | 처리 |
|------------|---------------|------|
| DUCKING    | duck (any)    | **REJECT** (-EBUSY) |
| DUCKED     | duck level < current | **ACCEPT** |
| DUCKED     | duck level >= current | **REJECT** (-EBUSY) |
| UNDUCKING  | duck level < current_transition | **ACCEPT** (unduck 중단, 재 duck) |
| UNDUCKING  | duck level >= current_transition | **REJECT** (-EBUSY) |
| DUCKED/DUCKING | unduck | **ACCEPT** (DUCKED), **REJECT** (DUCKING) |

→ "min duck level 유지": 항상 현재보다 더 aggressive한 요청만 수락

---

## 핵심 데이터 구조

```c
struct ramp_state {
    float    from_level;
    float    to_level;
    uint64_t start_time_ns;
    uint64_t duration_ns;
    bool     active;
};

struct duck_ctx {
    struct spa_list      link;
    struct impl         *impl;
    char                *target_role;
    enum pw_duck_state   state;
    float                current_level;
    float                duck_target;
    struct ramp_state    ramp;
    struct spa_source   *timer;
    struct spa_list      target_nodes;
};

struct impl {
    struct pw_context     *context;
    struct pw_impl_module *module;
    struct spa_hook        context_listener;
    struct spa_hook        module_listener;
    struct spa_list        duck_contexts;
};
```

---

## 테스트 케이스 (`test/test-role-ducking.c`)

1. `role_ducking_module_loads`
2. `role_ducking_initial_state_unducked`
3. `role_ducking_duck_reduces_volume`
4. `role_ducking_unduck_restores_volume`
5. `role_ducking_ducking_in_progress_rejects`
6. `role_ducking_ducked_lower_level_accepted`
7. `role_ducking_ducked_higher_level_rejected`
8. `role_ducking_unducking_lower_level_accepted`
9. `role_ducking_unducking_higher_level_rejected`
10. `role_ducking_state_transitions_immediate`
11. `role_ducking_state_transitions_timed`
12. `role_ducking_no_volume_no_crash`
13. `role_ducking_late_target_gets_current_level`
14. `role_ducking_independent_roles`
15. `role_ducking_invalid_args_rejected`

---

## Volume Implementation Detail

- 배열 기반 `SPA_PROP_channelVolumes`를 직접 연산하는 대신, PipeWire의 `audioconvert` 안정성을 활용하여 스칼라 기반 `SPA_PROP_volume` 및 내장 램프 파라미터 `SPA_PROP_volumeRampTime`을 사용하도록 전환되었습니다.
- `duration_ms == 0`인 즉각 전환(Immediate duck/unduck) 요청 시, 기존 진행 중이던 ramp를 완전히 중지(stop_ramp)하고 목표 볼륨을 즉각 노드 파라미터로 반영하는 로직이 적용되었습니다.

---

## 빌드

```meson
pipewire_module_role_ducking = shared_library(
  'pipewire-module-role-ducking',
  [ 'module-role-ducking.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : modules_install_dir,
  install_rpath: modules_install_dir,
  dependencies : [spa_dep, pipewire_dep],
)
```
