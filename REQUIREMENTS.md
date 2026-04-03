# PipeWire Development Requirements

## Status Legend
- [ ] Not started
- [x] Completed
- 🚧 In progress

## Requirements

### REQ-1: Custom Access Control for Recording [x] _(access 브랜치)_

클라이언트가 recording(capture)을 시도할 때 클라이언트 PID 기반으로 허용/거부한다.

**조건:**
- 클라이언트 연결 시 `SO_PEERCRED`로 확인되는 PID를 기준으로 판단
- 현재: PID 짝수 → grant, PID 홀수 → deny
- 추후: 외부 라이브러리로 교체 예정

**구현:**
- `src/modules/module-protocol-native.c` - `client_new()`:
  - accept()'d 소켓 fd를 `pipewire.sec.fd` 프로퍼티에 저장
- `src/pipewire/impl-client.c` - `pw_impl_client_register()`:
  - `pipewire.sec.fd`를 보호 프로퍼티 목록에 추가 (클라이언트 측 위조 방지)
- `src/pipewire/impl-core.c` - `core_create_object()`:
  - 노드 생성 **전에** `pipewire.sec.fd`로 `SO_PEERCRED`를 호출해 실제 PID 확인
  - PID 홀수 → `-EACCES` 에러 반환 + `pw_log_warn` 출력 (노드 생성 차단)
  - PID 짝수 → 허용
  - 외부 라이브러리 연동 위치에 `TODO` 주석 표시
  - *(주의: `global_added`에서 `pw_global_destroy()` 호출은 use-after-free segfault 유발)*

**테스트:** `test/test-record-access.c`

| 테스트 | 내용 | 결과 |
|--------|------|------|
| `record_access_pid_property_set` | 클라이언트 연결 시 `PW_KEY_SEC_PID`가 registry에서 조회되고 `getpid()`와 일치하는지 확인 | PASS |
| `record_access_capture_pid_parity` | `getpid() % 2`로 기대 결과를 결정하고 실제 스트림 상태와 비교. 짝수 PID → PAUSED, 홀수 PID → ERROR. SKIP 없이 항상 실행됨 | PASS |

> **설계:** `pipewire.sec.fd`는 서버가 accept()한 소켓 fd로, 클라이언트가 변조할 수 없다.
> `SO_PEERCRED`로 커널에서 직접 peer PID를 읽으므로 신뢰할 수 있다.
> 테스트에서 `getpid()`로 자신의 PID를 알고 기대 결과를 결정할 수 있어 결정적이다.

**테스트 실행 방법:**

```bash
# 전체 테스트 실행 (meson)
meson test -C build test-record-access -v

# 특정 테스트만 실행
build/test/test-record-access --filter-test=record_access_pid_property_set
build/test/test-record-access --filter-test=record_access_capture_pid_parity

# gdb 디버깅 시 (fork 없이 실행)
build/test/test-record-access --no-fork --filter-test=record_access_capture_pid_parity

# Helvum으로 시각 확인 (짝수 PID일 때 30초 대기 중 출력되는 커맨드 사용)
PIPEWIRE_DEBUG=2 build/test/test-record-access --no-fork --filter-test=record_access_capture_pid_parity --verbose
# stderr에 출력된 커맨드를 다른 터미널에서 실행:
# PIPEWIRE_REMOTE=pwtest-pw-0 XDG_RUNTIME_DIR=<tmpdir> helvum
```

---

### REQ-2: Role-Based Audio Ducking — Handle API [x] _(access 브랜치)_

특정 role의 스트림 볼륨을 handle 기반 API로 duck/unduck. 복수 caller의 동시 요청 충돌 규칙 포함.

**세부 요구사항:** `requirements/req1.md` (단일 manager API) · `requirements/req2.md` (handle 기반 API)

**구현:** `src/modules/module-role-ducking.c`

**테스트:** `test/test-role-ducking.c` — 23개 전체 통과 (`meson test -C build test-role-ducking`)

**커밋:**
- `05d849656` ducking: add REQ-2 handle-based API requirements and tests
- `b3499f58c` ducking: implement module-role-ducking with handle-based API (REQ-1 + REQ-2)
- `5123a04c8` ducking: fix use-after-free when node destroyed before handle

> **버그 수정 (`5123a04c8`):** `get_or_create_duck_ctx()`에서 기존 노드 추가 시 destroy 리스너 미등록
> → 노드 해제 후 `apply_volume_to_all()` 호출로 use-after-free 발생 (meson `MALLOC_PERTURB_` 환경에서 크래시)
> 
> **버그 수정 (PR #7 / 대화형 앱 추가):** 
> - 즉각적인(duration=0) Ducking 시 램프 정지를 하지 않아 목표 볼륨이 덮어써지지 않는 문제 해결
> - Unducking 도중 자신을 멈추고 새 Ducking 요청 시 REQ-2-4가 잘못 발동되는 논리적 오류 수정
> - `SPA_PROP_volumeRampTime` 등 스칼라 기반 Properties로 볼륨 방식 전환
> - 사용자가 소리를 시연하고 테스트 가능한 인터랙티브 샘플 앱(`src/tools/pw-duck-interactive.c`) 신규 구현
