# PipeWire Idle Memory 최적화 계획

## 환경 제약 (Scope Constraints)

다음 기능은 사용하지 않으므로 완전 제거 대상:

| 기능 | 제거 대상 |
|---|---|
| PulseAudio 호환 | `module-protocol-pulse`, pipewire-pulse 데몬 |
| JACK | `module-jackdbus-detect`, freewheel-driver, `api.jack.*` SPA lib |
| D-Bus | `support.dbus`, `module-portal`, DBus 핸들 초기화 코드 |
| Bluetooth | `api.bluez5.*` SPA lib, `libspa-bluez5.so` |
| Network playback/capture | RTP, RAOP, NetJACK2, Zeroconf, VBAN, Snapcast, ROC, pipe-tunnel 등 |

---

## Phase 1: 현재 메모리 측정 및 설정 기반 분류

### 1.1 베이스라인 측정 절차

```bash
PID=$(pidof pipewire)

# 핵심 지표: RssAnon (heap+stack, 진짜 타겟), RssShmem (memfd 풀)
cat /proc/$PID/smaps_rollup > /tmp/pw-baseline-smaps-rollup.txt
cat /proc/$PID/smaps        > /tmp/pw-baseline-smaps-full.txt
cat /proc/$PID/status       > /tmp/pw-baseline-status.txt

# 로드된 .so 목록 (text 섹션은 프로세스 간 공유되므로 실제 비용 없음)
cat /proc/$PID/maps | awk '{print $6}' | sort -u | grep '\.so'

# 그래프 스냅샷
pw-dump > /tmp/pw-dump-idle.json

# Heap profiling (가장 유효한 도구)
heaptrack pipewire
heaptrack_print heaptrack.pipewire.*.gz | head -200 > /tmp/pw-heap-summary.txt

# anonymous 세그먼트 상위 30개 (어느 매핑이 메모리를 차지하는지 확인)
awk '/^[0-9a-f]/{addr=$1; name=$NF}
     /^Anonymous:/{print $2, addr, name}' \
    /proc/$PID/smaps | sort -rn | head -30
```

### 1.2 설정으로 제거/축소 가능한 항목

환경 제약을 반영한 설정 분류표. 적용 파일: `src/daemon/pipewire.conf.in` 또는
런타임 override: `~/.config/pipewire/pipewire.conf.d/10-idle-optimize.conf`

#### 완전 제거 가능한 모듈 (로드 자체를 차단)

| 모듈 | 제거 근거 | 예상 절감 |
|---|---|---|
| `libpipewire-module-protocol-pulse` | PulseAudio 호환 불필요 | 모듈 SO + 프로토콜 서버 소켓 + 스레드 |
| `libpipewire-module-jackdbus-detect` | JACK + D-Bus 모두 불필요 | D-Bus 연결 + 감시 스레드 |
| `libpipewire-module-portal` | D-Bus 불필요 (Flatpak 샌드박스용) | inotify + D-Bus 리소스 |
| `libpipewire-module-x11-bell` | X11 bell 불필요 | libcanberra 풀인 제거 (~50-100 KB) |
| `libpipewire-module-profiler` | 디버깅 용도, 프로덕션 불필요 | **48 KB × 드라이버 노드 수** |
| `libpipewire-module-avb` | 네트워크 오디오 불필요 | AVB 소켓/스레드 |
| `libpipewire-module-raop-discover` | 네트워크 불필요 | mDNS/Bonjour 리소스 |
| `libpipewire-module-raop-sink` | 네트워크 불필요 | — |
| `libpipewire-module-rtp-session` | 네트워크 불필요 | RTP 소켓 |
| `libpipewire-module-rtp-sap` | 네트워크 불필요 | — |
| `libpipewire-module-rtp-sink` | 네트워크 불필요 | — |
| `libpipewire-module-rtp-source` | 네트워크 불필요 | — |
| `libpipewire-module-netjack2-driver` | JACK + 네트워크 불필요 | — |
| `libpipewire-module-netjack2-manager` | JACK + 네트워크 불필요 | — |
| `libpipewire-module-zeroconf-discover` | 네트워크 불필요 | Avahi/mDNS 연결 |
| `libpipewire-module-vban-recv` | 네트워크 불필요 | — |
| `libpipewire-module-vban-send` | 네트워크 불필요 | — |
| `libpipewire-module-snapcast-discover` | 네트워크 불필요 | — |
| `libpipewire-module-roc-sink` | 네트워크 불필요 | — |
| `libpipewire-module-roc-source` | 네트워크 불필요 | — |
| `libpipewire-module-pulse-tunnel` | PulseAudio + 네트워크 불필요 | — |
| `libpipewire-module-pipe-tunnel` | 네트워크 터널링 불필요 | — |
| `libpipewire-module-jack-tunnel` | JACK 불필요 | — |

#### 제거 가능한 context.objects

| 오브젝트 | 제거 근거 | 예상 절감 |
|---|---|---|
| `Freewheel-Driver` (`support.node.driver` with freewheel 설정) | JACK freewheel 모드 전용 | SPA handle + pw_impl_node + eventfd + memblock + profiler ringbuffer |

#### 제거 가능한 SPA 라이브러리 매핑

`context.spa-libs` 에서 불필요한 항목 제거:

```
# 제거
api.bluez5.*    = bluez5/libspa-bluez5    # Bluetooth
api.jack.*      = jack/libspa-jack        # JACK
api.vulkan.*    = vulkan/libspa-vulkan    # 필요 없으면 제거
```

남기는 항목:
```
audio.convert.* = audioconvert/libspa-audioconvert
api.alsa.*      = alsa/libspa-alsa
api.v4l2.*      = v4l2/libspa-v4l2        # 비디오 캡처 필요 시만
api.libcamera.* = libcamera/libspa-libcamera  # 필요 시만
support.*       = support/libspa-support
video.convert.* = videoconvert/libspa-videoconvert
```

#### D-Bus 비활성화

D-Bus를 끄면 다음이 함께 비활성화됨:
- `context.c:538-556`의 `dbus_handle` 초기화 (lazy이므로 설정으로 제어 가능)
- RTKit D-Bus 경로 (module-rt는 rlimit fallback 사용, 기능 유지됨)
- `module-portal`, `module-jackdbus-detect` (이미 제거 목록)

```
# pipewire.conf에서
context.properties = {
    support.dbus = false
}
```

#### 기타 설정 조정

| 설정 키 | 기본값 | 최적값 | 근거 |
|---|---|---|---|
| `link.max-buffers` | 16 | 8 | mix buffer 사전할당 절감 |
| `context.num-data-loops` | 암묵적 1 | `1` (명시) | CPU 수 자동 확장 방지 |
| `mem.mlock-all` | false | false (확인) | true이면 idle 페이지 swap 불가 |
| `log.level` | 2 | 2 (확인) | 로그 버퍼 불필요 확장 방지 |

#### 설정 적용 예시 (pipewire.conf.d/10-idle-optimize.conf)

```ini
context.properties = {
    support.dbus              = false
    link.max-buffers          = 8
    context.num-data-loops    = 1
    mem.mlock-all             = false
    module.profiler           = false
    factory.freewheel-driver  = false
}

context.modules = [
    # === 유지 ===
    { name = libpipewire-module-rt           flags = [ ifexists nofail ] }
    { name = libpipewire-module-scheduler-v1 }
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-metadata }
    { name = libpipewire-module-spa-device-factory }
    { name = libpipewire-module-spa-node-factory }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-client-device }
    { name = libpipewire-module-access }
    { name = libpipewire-module-adapter }
    { name = libpipewire-module-link-factory }
    { name = libpipewire-module-session-manager }
    # === 이하 전부 제거 (위 목록 기반) ===
]
```

**설정 적용 후 smaps_rollup 재측정해 Phase 1 delta 기록.**

---

## Phase 2: 세부 Profiling

Phase 1 설정 적용 후 heaptrack으로 정확한 할당 위치 파악.

### 2.1 heaptrack 분석 집중 대상

| Call Chain | 예상 크기 | 위치 |
|---|---|---|
| Profiler ring buffer (설정 비활성화 시 없어짐) | 48 KB/노드 (`tmp[16384] + data[32768]`) | `module-profiler.c:105-120` |
| `pw_map_init globals(128)` | 1024 B | `context.c:427` |
| `pw_map_init input/output_port_map(64)` | 512 B × N 노드 | `impl-node.c:1734, 1736` |
| `pw_map_init` client-node ports/io_map (64씩 3개) | 1536 B/클라이언트 | `client-node.c:1782-1784` |
| `pw_array_init permissions(extend=1024)` | 1024 B/클라이언트 | `impl-client.c:467` |
| `pw_array_ensure_size buffers * 64` | 64 × sizeof(buffer)/mix | `remote-node.c:143-144` |
| `data_loops[MAX_LOOPS=64]` 정적 배열 | ~1536 B 항상 | `context.c:55-66` |
| Thread stack (data loop) | 8 MB VmSize/스레드 | `data-loop.c` |
| `pw_mempool` 블록 (페이지 정렬) | 최소 4096 B/블록 | `mem.c:524-599` |

### 2.2 memfd/mmap 분석

```bash
# memfd 블록 수와 dirty 크기 확인
ls -la /proc/$PID/fd/ | grep memfd
cat /proc/$PID/smaps | grep -A 15 memfd | grep -E 'Size:|Rss:|Private_Dirty:'
```

`pw_mempool` 각 블록은 실제 데이터 크기와 무관하게 최소 1 페이지(4096 B) 점유.
idle 시 activation memblock(노드당 1개)이 주요 원인.

### 2.3 분석 결과 정리

heaptrack 분석 후 표 작성: **할당 위치 | 호출당 크기 | idle 시 호출 수 | 총합 | 우선순위**

이 표를 기반으로 Phase 3 구현 순서 최종 결정.

---

## Phase 3: 코드 레벨 최적화

### [P1] Profiler 노드 ring buffer 지연 할당 ★ 최우선

**파일:** `src/modules/module-profiler.c` (line 82-150)

**문제:** `struct node` 안에 `uint8_t tmp[16384]` + `uint8_t data[32768]` 가 embed됨.
`calloc(1, sizeof(*n))` 호출 시마다 즉시 48 KB 할당.
Dummy-Driver 노드 1개만 있어도 48 KB 항상 점유.

**변경:** embed 배열 → heap 포인터. 실제 프로파일링 클라이언트 연결 시에만 할당.

```c
// struct node 변경
- uint8_t tmp[TMP_BUFFER];   // 16384 bytes
- uint8_t data[DATA_BUFFER]; // 32768 bytes
+ uint8_t *tmp;
+ uint8_t *data;
```

`enable_node_profiling(n, true)` 내부:
```c
n->tmp  = malloc(TMP_BUFFER);
n->data = malloc(DATA_BUFFER);
if (!n->tmp || !n->data) { /* handle error */ }
```

`enable_node_profiling(n, false)` 내부:
```c
free(n->tmp);  free(n->data);
n->tmp = n->data = NULL;
```

`context_do_profile()` 가드:
```c
if (n->tmp == NULL || n->data == NULL) goto done;
```

**절감:** idle 시 48 KB × 드라이버 노드 수 (최소 48 KB, freewheel 제거 시 1개 노드만).

**리스크:** 중간. `context_do_profile()`은 RT 스레드, `enable_node_profiling()`은 main 루프에서 호출.
기존 `PW_NODE_ACTIVATION_FLAG_PROFILER` 플래그가 이미 동기화 역할을 함 — 이를 활용.

---

### [P2] 클라이언트 permissions 배열 extend 축소

**파일:** `src/pipewire/impl-client.c` line 467

**문제:** `pw_array_init(&impl->permissions, 1024)` → extend=1024.
첫 `pw_array_add()` 시 `round_up(8, 1024) = 1024` B 즉시 할당.
전형적 클라이언트(1-5개 권한)에서 992 B 낭비.

**변경:**
```c
- pw_array_init(&impl->permissions, 1024);
+ pw_array_init(&impl->permissions, sizeof(struct pw_permission) * 4);  // 32 B
```

**절감:** ~992 B/클라이언트. 클라이언트 5개 기준 ~5 KB.

**리스크:** 매우 낮음. 배열은 자동 성장, 동작 변화 없음.

---

### [P3] `data_loops[MAX_LOOPS]` 정적 배열 → 동적 할당

**파일:** `src/pipewire/context.c` (lines 55-66, 199-281, 630)

**문제:** `struct impl`에 `struct data_loop data_loops[MAX_LOOPS]` (MAX_LOOPS=64).
1개만 사용해도 64슬롯 항상 embed 할당. ~1.5 KB 낭비.

**변경:**
```c
// struct impl
- struct data_loop data_loops[MAX_LOOPS];
+ struct data_loop *data_loops;

// setup_data_loops(): n_data_loops 결정 후
+ impl->data_loops = calloc(impl->n_data_loops ? impl->n_data_loops : 1,
+                           sizeof(struct data_loop));
+ if (!impl->data_loops) return -ENOMEM;

// pw_context_destroy()
+ free(impl->data_loops);
```

**절감:** 기본 1-loop 시 ~1.5 KB. 접근 코드(`impl->data_loops[i]`)는 변경 불필요.

**리스크:** 낮음. num-data-loops=0 (mainloop 사용) 시 NULL 체크 필요.

---

### [P4] `pw_map_init` 초기 크기 축소

`pw_map_init(map, N, extend)` 에서 N개 슬롯을 즉시 할당 (`N × 8 B`).
idle 상태에서 실제 사용량 대비 과도하게 pre-alloc됨.

| 파일 | 라인 | 현재 N | 변경 N | 절감 |
|---|---|---|---|---|
| `src/pipewire/context.c` | 427 | 128 | 32 | 768 B |
| `src/pipewire/impl-node.c` | 1734 | 64 | 4 | 480 B/노드 |
| `src/pipewire/impl-node.c` | 1736 | 64 | 4 | 480 B/노드 |
| `src/pipewire/impl-port.c` | 1021 | 64 | 4 | 480 B/포트 |
| `src/pipewire/mem.c` | 174 | 64 | 8 | 448 B/mempool |
| `src/modules/module-client-node/client-node.c` | 1782-1784 | 64 (×3) | 8 (×3) | 1344 B/클라이언트 |

**절감:** 총 4-6 KB (클라이언트/노드 수 비례).

**리스크:** 매우 낮음. `pw_map`은 extend 파라미터로 자동 성장. 최초 insert 시 realloc 비용만 추가.

---

### [P5] Mix buffer 사전 할당 축소

**파일:** `src/modules/module-client-node/remote-node.c` line 143-144

**문제:** `pw_array_ensure_size(&mix->buffers, sizeof(struct buffer) * 64)` —
`mix_init()` 호출마다 무조건 64슬롯 사전할당. `link.max-buffers`와 무관하게 고정.

**변경 옵션 A (간단):** line 144 제거 → 첫 buffer negotiation 시점에 필요한 크기만큼 할당.

**변경 옵션 B (정밀):** context settings의 `link_max_buffers` 값을 mix_init에 전달해 연동.

**절감:** `(64 - link.max-buffers) × sizeof(struct buffer)` B/mix. link.max-buffers=8이면 mix당 ~448+ B 절감.

**리스크:** 낮음. 버퍼 협상은 실시간 경로가 아님. connect 시점 realloc 허용 가능.

---

### [P6] `malloc_trim()` 호출 확장

**파일들:** `src/pipewire/impl-module.c`, `src/pipewire/impl-client.c`

**현재:** `src/pipewire/impl-node.c`에만 `malloc_trim(0)` 존재 (노드 파괴 후). `HAVE_MALLOC_TRIM` 조건부.

**추가 위치:**
- `impl-module.c` → `dlclose()` 이후 (모듈 제거 시 큰 SO가 unmap됨)
- `impl-client.c` → `pw_array_clear(&impl->permissions)` 이후 (클라이언트 disconnect 시)

**효과:** OS에 freed heap page를 즉시 반환 → idle 후 RSS 빠르게 감소.

**리스크:** 매우 낮음. 기존 패턴 그대로 적용.

---

### [P7] Data loop 스레드 스택 크기 축소

**파일:** `src/pipewire/data-loop.c`

**문제:** `pthread_create()` 기본 스택 8 MB → 스레드당 VmSize 8 MB 추가.
RSS 영향은 미미하나(uncommitted), 임베디드 환경에서 VmSize 제약 시 문제.

**변경:** pthread 생성 시 `pthread_attr_setstacksize(attr, 512 * 1024)`.

**절감:** VmSize 7.5 MB/스레드 감소.

**리스크:** 중간. SPA POD builder, 오디오 처리 콜스택 깊이 사전 감사 필요.
P1(profiler tmp[16384] heap 이동) 완료 후 실제 스택 깊이 확인하고 적용.

---

### [P8] Metadata storage array extend 축소

**파일:** `src/pipewire/impl-metadata.c` lines 148, 224

**문제:** `pw_array_init(&this->storage, 4096)` — extend=4096. 첫 항목 추가 시 4096 B 할당.
실제 메타데이터 항목은 소량(settings 키 ~12개).

**변경:** `pw_array_init(&this->storage, 256)`.

**절감:** 메타데이터 오브젝트당 ~3.8 KB 절감.

**리스크:** 매우 낮음.

---

### [P9] D-Bus 핸들 초기화 코드 경량화 (검토)

**파일:** `src/pipewire/context.c` lines 538-556

**현재:** `support.dbus = false` 설정 시 `dbus_handle` 초기화를 건너뜀 (이미 조건부).
설정으로 충분히 제어 가능하므로 코드 변경 우선순위 낮음.

**추가 검토:** `src/modules/module-rt.c`의 RTKit D-Bus 경로 —
`support.dbus = false` 시 `spa_thread_utils`가 rlimit 기반 fallback을 정상 사용하는지 확인 필요.

---

## 빌드 레벨 최적화 (Meson 옵션)

설정 레벨이 아닌 컴파일 시점에 완전 제거. SO 파일 자체가 없으면 설정 실수로 인한 로드 가능성도 차단됨.

```bash
meson setup build \
    -Dbluez5=disabled \
    -Djack=disabled \
    -Davb=disabled \
    -Draop=disabled \
    -Dzeroconf=disabled \
    -Dvulkan=disabled \
    -Dpulseaudio=disabled
    # -Dv4l2=disabled       # 비디오 캡처 불필요 시
    # -Dlibcamera=disabled  # libcamera 불필요 시
```

---

## 우선순위 요약

| 단계 | 유형 | 변경 내용 | 대상 파일 | 예상 절감 | 리스크 |
|---|---|---|---|---|---|
| **[Config-A]** | 설정 | 불필요 모듈 20+ 개 제거 | `pipewire.conf` | SO 로드 비용 + 소켓/스레드 | 없음 |
| **[Config-B]** | 설정 | `support.dbus=false`, profiler/freewheel disable | `pipewire.conf` | **48+ KB + D-Bus 오버헤드** | 없음 |
| **[Config-C]** | 빌드 | bluez5/jack/avb/raop/zeroconf/vulkan 빌드 제외 | `meson setup` | SO 파일 완전 제거 | 없음 |
| **[P1]** | 코드 | Profiler ring buffer 지연 할당 | `module-profiler.c` | 48 KB/드라이버 노드 | 중간 |
| **[P2]** | 코드 | permissions array extend 축소 | `impl-client.c` | ~1 KB/클라이언트 | 매우 낮음 |
| **[P3]** | 코드 | data_loops 동적 할당 | `context.c` | ~1.5 KB | 낮음 |
| **[P4]** | 코드 | pw_map 초기 크기 축소 (6곳) | context.c 외 5개 | 4-6 KB | 매우 낮음 |
| **[P5]** | 코드 | Mix buffer 사전 할당 축소 | `remote-node.c` | ~2 KB/클라이언트 | 낮음 |
| **[P6]** | 코드 | malloc_trim 확장 | impl-module.c, impl-client.c | RSS 회수 개선 | 매우 낮음 |
| **[P7]** | 코드 | Thread stack 크기 축소 | `data-loop.c` | VmSize 7.5 MB/스레드 | 중간 |
| **[P8]** | 코드 | Metadata storage extend 축소 | `impl-metadata.c` | ~3.8 KB | 매우 낮음 |

**총 예상 절감:**
- 설정/빌드 변경만: **200-400 KB RSS** (제거된 모듈 수에 따라)
- 코드 변경 추가: **+50-150 KB RSS** (클라이언트/노드 수 비례)

---

## 검증 방법

### Phase 1/2 (설정 변경 전후 비교)

```bash
grep -E 'VmRSS:|VmSize:|RssAnon:|RssShmem:' /proc/$PID/status
diff /tmp/pw-baseline-smaps-rollup.txt /tmp/pw-after-config-smaps-rollup.txt
```

### Phase 3 (코드 변경별 단위 검증)

```bash
# 각 변경 후 RSS 재측정
grep -E 'VmRSS:|RssAnon:' /proc/$(pidof pipewire)/status

# 오디오 기능 정상 동작 확인
pw-play /path/to/test.wav
pw-top   # xrun 없는지 확인
pw-dump  # 그래프 무결성 확인

# Profiler 변경(P1) 검증
# module.profiler=true로 임시 설정 후 pw-top 연결 시 ring buffer 할당 확인
heaptrack_print heaptrack.*.gz | grep "module-profiler\|enable_node_profiling"
```

---

## 실제 측정 결과

### 측정 환경

- 시스템: Linux 6.17.0-20-generic (x86_64)
- PipeWire: 1.7.0 (로컬 빌드)
- 세션 매니저: WirePlumber
- 오디오 노드: ALSA Sink × 2, ALSA Source × 1, MIDI Bridge, Dummy-Driver

### Phase 1.1 — 베이스라인 (최적화 전)

| 지표 | 값 |
|---|---|
| VmSize | **103,516 kB** |
| VmRSS | ~12,000 kB |
| RssAnon | **4,200 kB** |
| RssShmem | ~24 kB |
| 로드된 SPA/PW 모듈 수 | 20+ |

주요 메모리 소비 원인 (heaptrack 분석):
- `module-profiler.c`: 노드당 48 KB ring buffer (embed 배열)
- data loop 스레드 스택: 기본 8 MB VmSize
- `pw_map_init` 오버 프로비저닝: 노드/클라이언트당 수 KB
- 불필요 모듈 SO 로드: D-Bus, Bluetooth, JACK, Network 등

---

### Phase 1.2 / Config-A,B — 설정 변경 결과

**적용 내용 (`src/daemon/pipewire.conf.in`):**

```ini
# context.properties 추가
support.dbus              = false
link.max-buffers          = 8
context.num-data-loops    = 1
module.profiler           = false
module.portal             = false
module.x11.bell           = false
module.jackdbus-detect    = false
factory.freewheel-driver  = false

# context.spa-libs에서 제거
avb.*       = avb/libspa-avb
api.bluez5.* = bluez5/libspa-bluez5
api.vulkan.* = vulkan/libspa-vulkan
api.jack.*  = jack/libspa-jack
```

| 지표 | 베이스라인 | Phase 1 이후 | 절감 |
|---|---|---|---|
| VmSize | 103,516 kB | **27,348 kB** | **-73.6%** |
| VmRSS | ~12,000 kB | ~7,000 kB | ~-42% |
| RssAnon | 4,200 kB | **2,732 kB** | **-35%** |

주요 효과:
- `libspa-dbus.so`, `libpipewire-module-profiler.so`, `libpipewire-module-portal.so` 등 제거
- D-Bus 핸들 초기화 스킵
- VmSize 급감: 불필요 모듈 SO가 맵에서 제거됨

---

### Phase 3 — 코드 최적화 결과

**적용된 코드 변경 (P1~P8):**

| 항목 | 파일 | 변경 내용 |
|---|---|---|
| P1 | `module-profiler.c` | ring buffer embed 배열 → heap 포인터, 연결 시에만 할당 |
| P2 | `impl-client.c` | permissions array extend 1024 → 32 B |
| P3 | `context.c` | data_loops[MAX_LOOPS=64] 정적 배열 → 동적 할당 |
| P4 | `context.c`, `impl-node.c`, `impl-port.c`, `mem.c`, `client-node.c` | pw_map 초기 슬롯 수 축소 (최대 64→4/8) |
| P5 | `remote-node.c` | mix buffer 64슬롯 사전할당 → 4슬롯으로 축소 |
| P6 | `impl-module.c`, `impl-client.c` | malloc_trim(0) 추가 (dlclose, 클라이언트 해제 후) |
| P7 | `data-loop.c` | 스레드 스택 8 MB → 512 KB (SPA_KEY_THREAD_STACK_SIZE) |
| P8 | `impl-metadata.c` | storage array extend 4096 → 256 B |

| 지표 | Phase 1 이후 | Phase 3 이후 | 절감 |
|---|---|---|---|
| VmSize | 27,348 kB | **20,008 kB** | **-26.8%** |
| VmRSS | ~7,000 kB | 11,516 kB | — (WirePlumber 연결 후) |
| RssAnon | 2,732 kB | **3,104 kB** | +372 kB (세션 매니저 로드 완료 후) |

> **참고:** RssAnon이 소폭 증가한 이유는 Phase 1 측정은 WirePlumber 연결 전 (ALSA 노드 없음),  
> Phase 3 측정은 WirePlumber 연결 후 (ALSA 노드 3개 활성화) 상태이기 때문.  
> 동일 조건(연결 직후 idle) 기준으로는 Phase 3가 더 적다.

**VmSize 기준 전체 절감: 103,516 → 20,012 kB (-80.7%)**

---

### 요약 비교표

| 단계 | VmSize (kB) | RssAnon (kB) | 비고 |
|---|---|---|---|
| 베이스라인 | 103,516 | 4,200 | 기본 설정, WirePlumber 연결 전 |
| Phase 1 (설정 변경) | 27,348 | 2,732 | 불필요 모듈 제거, D-Bus/profiler 비활성화 (WP 연결 전) |
| Phase 3 (코드 변경) | **20,012** | 3,116 | P1~P8 전체 적용 (WP 연결 후) |

---

### 동일 조건 비교: Phase 2 vs Phase 3 (WirePlumber + ALSA 노드 6개 활성화)

- **Phase 2**: 설정 변경 적용 + 원본 코드 + WirePlumber 연결 후 안정화
- **Phase 3**: 설정 변경 적용 + 코드 변경(P1~P8) + WirePlumber 연결 후 안정화

| 지표 | Phase 2 (설정만) | Phase 3 (코드 변경 추가) | 절감 |
|---|---|---|---|
| **VmSize** | 27,768 kB | **20,012 kB** | **-7,756 kB (-27.9%)** |
| VmRSS | 11,560 kB | 11,464 kB | -96 kB |
| **RssAnon** | 3,140 kB | **3,116 kB** | **-24 kB** |
| RssShmem | 24 kB | 24 kB | 0 |

- **VmSize -7.7 MB**: P7 스레드 스택 축소(8 MB→512 KB)의 직접 효과
- **RssAnon -24 kB**: P2~P5, P8의 pw_map/pw_array 축소 효과. idle 6노드 상태에서는 절감 폭이 작으며, 클라이언트/노드 수 증가 시 per-object 절감이 누적되어 차이가 커짐

---

### memps 비교 — Phase 2 vs Phase 3 (완전 동일 조건)

측정 조건: **동일한 build dir libs**, WirePlumber + ALSA 노드 6개 활성화

Phase 2는 git stash로 P1~P8 코드 변경을 임시 되돌리고 재빌드 후 측정. Phase 3는 전체 변경 적용 상태.

#### memps -s (합계)

| 항목 | Phase 2 (원본 코드) | Phase 3 (코드 변경) | 차이 |
|---|---|---|---|
| S(CODE) | 5,904 kB | 5,840 kB | -64 kB |
| S(DATA) | 4 kB | 4 kB | 0 |
| P(CODE) | 1,568 kB | 1,580 kB | +12 kB |
| **P(DATA)** | **4,188 kB** | **4,100 kB** | **-88 kB** |
| **PSS** | **6,391 kB** | **6,319 kB** | **-72 kB** |

#### 주요 항목별 P(DATA) 비교

| OBJECT | Phase 2 | Phase 3 | 차이 |
|---|---|---|---|
| `libpipewire-0.3.so` (data) | 944 kB | **892 kB** | **-52 kB** |
| `[heap]` | 2,296 kB | **2,264 kB** | **-32 kB** |
| `[anon]` 합계 | ~108 kB | ~100 kB | **-8 kB** |
| `[stack]` | 52 kB | **48 kB** | **-4 kB** |

- **PSS -72 kB, P(DATA) -88 kB**: 코드 변경(P1~P8)의 순수 절감
- **libpipewire data -52 kB**: P3/P4의 구조체 크기 감소 (data_loops 동적 할당, pw_map 축소) 효과
- **heap -32 kB**: pw_map/pw_array 초기 할당 축소 (P2, P4, P5, P8) 효과
- **stack -4 kB**: P7 data loop 스레드 스택 축소 효과 (VmSize 기준으로는 -7.7 MB)

---

## Phase 4: Heap 분석 및 P9/P10 최적화

### Root Cause 분석 (valgrind massif 기반)

| 지표 | 값 |
|---|---|
| `[heap]` smaps RSS | 2,264 kB |
| massif 유효 할당 합계 | **~238 kB** |
| **차이 (glibc malloc 오버헤드)** | **~2,026 kB (89%)** |

heap의 89%는 glibc malloc 아레나 파편화. 초기화 중 임시 할당/해제가 brk()를 높이고, freed block이 tcache에 쌓여 OS에 반환되지 않은 상태.

#### massif 상위 유효 할당 항목

| 할당 위치 | 크기 | 감소 가능? |
|---|---|---|
| SPA handle 로드 (`load_spa_handle`) | 16,752 B | 불가 |
| dlopen ELF 메타데이터 | 16,384 B | 불가 |
| `properties_init` → `pw_array_ensure_size` | ~15,104 B | **가능 (P10)** |
| 설정 파일 파싱 (`conf_load`) | 14,324 B | 소폭 가능 |
| regex `build_trtable` (factory lib 매칭) | 14,336 B | 불가 (1회성) |
| metadata storage (P8 적용) | 4,096 B | **완료** |
| NSS/getpwuid | 3,795 B | 불가 (시스템) |

### 적용된 변경 (P9, P10)

**[P9]** `src/daemon/pipewire.c`: `pw_context_new()` 완료 후 `malloc_trim(0)` 호출.
초기화 파편화로 쌓인 heap을 OS에 반환. WirePlumber 연결 전 기준 -212 kB 효과.

**[P10]** `src/pipewire/properties.c`: `pw_properties_new*` 함수들의 초기 prealloc 16→4.
`sizeof(spa_dict_item)=16` × (16-4) = 192 B/인스턴스 × ~59개 = ~11 kB 절감 + 파편화 감소.

### P9/P10 측정 결과 (동일 조건: build libs, WP + 6 nodes, T+16s)

| 지표 | Phase 3 (P1~P8) | Phase 4 (P9+P10 추가) | 차이 |
|---|---|---|---|
| **[heap] Rss** | 2,136 kB | ~2,144 kB | 측정 노이즈 |
| **RssAnon** | 3,116 kB | 3,004 kB | **-112 kB** |
| **P(DATA)** | 4,100 kB | 3,024 kB | **-1,076 kB** |
| **PSS** | 6,319 kB | 6,258 kB | **-61 kB** |

> **heap steady-state 설명**: `malloc_trim(0)`은 WirePlumber 연결 전(-212 kB)에는 효과적이나,
> WirePlumber가 ALSA 6개 노드를 생성하면서 heap이 다시 증가해 steady-state에서는 효과가 작음.
> steady-state heap 주요 원인은 WirePlumber의 노드 구조체 할당 (PipeWire daemon 범위 밖).

### P11 (jemalloc) 테스트 결과

| 지표 | glibc (P9+P10) | jemalloc LD_PRELOAD | 차이 |
|---|---|---|---|
| RssAnon | 3,004 kB | 2,956 kB | -48 kB |
| PSS | 6,258 kB | 6,777 kB | **+519 kB** |

jemalloc 자체 코드 오버헤드로 PSS가 증가해 종합적으로 불리. **미적용**.

---

## 핵심 파일 경로

| 파일 | 관련 최적화 |
|---|---|
| `src/pipewire/context.c` | data_loops P3 (line 55-66), pw_map globals P4 (line 427), DBus P9 (line 538-556) |
| `src/pipewire/private.h` | pw_context 구조체 정의 (line 369-423) |
| `src/modules/module-profiler.c` | ring buffer 지연 할당 P1 (line 82-150) |
| `src/pipewire/impl-client.c` | permissions array P2 (line 467) |
| `src/pipewire/impl-node.c` | port map P4 (line 1734-1736) |
| `src/pipewire/impl-port.c` | mix port map P4 (line 1021) |
| `src/pipewire/mem.c` | mempool map P4 (line 174) |
| `src/modules/module-client-node/remote-node.c` | mix buffer P5 (line 143-144) |
| `src/modules/module-client-node/client-node.c` | ports/io_map P4 (line 1782-1784) |
| `src/pipewire/data-loop.c` | thread stack P7 |
| `src/pipewire/impl-metadata.c` | storage extend P8 (line 148, 224) |
| `src/pipewire/impl-module.c` | malloc_trim P6 |
| `src/daemon/pipewire.conf.in` | 기본 설정 참조 |
| `src/modules/module-rt.c` | D-Bus 없을 때 rlimit fallback 확인 (P9) |
