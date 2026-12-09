# 一维线性水锤试算服务（C++ 求解器 + 分段续算 API）

供水站关阀试验的无量纲一维线性水锤计算服务。基于**特征线法（MOC）**，
忽略摩擦；管长、截面积、液体密度和波速均取 1，上游为恒压水库。

本交付的求解核心为 **C++17**（`app/cpp/`，无第三方依赖），同时提供：

- 可链接的 C++ 类接口与 `extern "C"` ABI（`libwaterhammer.a` / `libwaterhammer.so`，
  头文件 `app/cpp/waterhammer.h`，C 链接示例 `app/cpp/link_check.c`）；
- 零依赖 POSIX socket HTTP 服务 `water-hammer-server`，**完整兼容原
  `GET|POST /water-hammer` 请求与响应**；
- 新增**分段试算 / 断点续算 API** `POST /water-hammer/segment`（及别名
  `/water-hammer/segments`、`/segment`、`/segments`），支持换进程凭状态令牌反复续算；
- `water-hammer-cli` 命令行驱动，便于台架脚本与跨进程验证；
- Docker Compose 一键启动（镜像内构建并运行 79 项 C++ 数值检查）。

`app/solver.py`、`app/main.py` 是最初的 Python 标准库参考实现，保留作为
数值预言机与原接口测试；C++ 结果与其逐点一致（见下文验收）。

## 物理模型

- 控制方程（`h` 为阀前相对压力，`v` 为沿管流向阀的流量）：

  ```
  ∂h/∂t + ∂v/∂x = 0      ∂v/∂t + ∂h/∂x = 0
  ```

- 初始条件：全管 `h = 0`、`v = 1`。
- 上游水库（x=0）：`h = 0`，波反射时压力反号；水库端往返时间 `2L/a = 2`。
- 阀（x=1）：阀流量 `qv(t)` 按每段策略变化（见分段 API）。
- 蓄能器顺应性 `C`（`C = 0` 表示拆下）：蓄液量变化 `V(t) = C·h(1,t)`，

  ```
  v(1,t) = qv(t) + dV/dt = qv(t) + C · dh(1,t)/dt
  ```

- 阀端边界化为局部 ODE `h + C·h′ = jp(t) − (qv−1)`，采用无条件稳定的
  向后欧拉格式；内部积分步长 `1/8192`，输出网格 `1/128`（每输出步 64 个内部步）。

### 断点状态为什么很小且能跨进程

阀端递推只需要 2 秒往返延迟窗内的一个量
`g[k] = 2·h[k] − jp[k]`（离开阀的反射不变量），因此状态只含一个长度
`16384` 的 double 环形延迟线（约 128 KiB）加少量标量（步号、`C`、当前
`h`、当前阀流量、段计数）。序列化采用带魔数、版本与 CRC32 的 64 字节
定长头 + 定长环，再做标准 Base64：

- 解码后状态 **131 136 字节（128.06 KiB）**；
- Base64 令牌 **174 848 字符（≈170.8 KiB）**，严格小于 **256 KiB**；
- 令牌自包含、与进程无关；截断、缺字节、非法 Base64、CRC 不符或版本不对
  一律返回 **4xx**；
- 续算时全局内部步号连续，断点前发出的波仍按其**原绝对时刻**被取回
  （例如断点在 0.25，`t=2.125` 取回的仍是 `t=0.125` 的 `g`）。

## 启动（Docker Compose，推荐）

```bash
docker compose up --build
# 服务监听 http://localhost:8000
```

镜像为多阶段构建：`gcc:12-bookworm` 内编译并执行 `make test`，运行阶段
`debian:bookworm-slim` 仅含静态链接的 `water-hammer-server`。健康检查使用
二进制自带的 `--healthcheck`，无需镜像内 curl/python。

原生构建（无需 Docker）：

```bash
make -C app/cpp all          # 服务、CLI、测试、静态/动态库
make -C app/cpp test         # 79 项 C++ 验收检查
make -C app/cpp linkcheck CC=gcc   # 编译并运行 C ABI 链接示例
app/cpp/water-hammer-server --port 8000
```

## 接口

### `GET /health`

```json
{"status":"ok","service":"water-hammer-cpp"}
```

### `GET /`

返回服务说明、取值范围与分段 API 契约。

### `GET|POST /water-hammer`（原接口，完全兼容）

输入参数（JSON body 或 query string；数字或数字字符串均可）：

| 参数 | 含义 | 范围 |
|---|---|---|
| `closure_time` | 关阀时长 `tc`：流量在 `[0,tc]` 由 1 匀速降到 0，之后保持 0 | 0.25 ～ 1 |
| `compliance` | 蓄能器顺应性 `C` | `1e-6` ～ 1；`0` 表示拆下蓄能器 |

返回字段与原 Python 服务一致：

`closure_time, compliance, accumulator_installed, time_window=[0,4],
time_step=1/128, sample_count=513, times[513], pressure[513],
volume_change[513], max_pressure_reading, peak_pressure`。

```bash
curl "http://localhost:8000/water-hammer?closure_time=0.5&compliance=0.5"

curl -X POST http://localhost:8000/water-hammer \
  -H 'Content-Type: application/json' \
  -d '{"closure_time": 0.5, "compliance": 0}'
```

参数越界/缺失/不可解析返回 `400 {"error": "..."}`，未知路径返回 `404`。

### `POST /water-hammer/segment`（分段试算 / 断点续算）

每调用一次计算**一段**。段时长必须是 `1/128` 的正整数倍；从 `t=0` 起
累计时长最多到 **16**（即最多 2048 个 `1/128` 单位 / 131072 个内部步）。

**首段**在请求中给出原范围顺应性 `compliance`（`0` 或 `[1e-6,1]`），
初始状态为全管 `h=0,v=1`、阀流量初值 1。

**续算段**在请求中带上一段响应里的 `state` 令牌（字段别名
`state_token` / `checkpoint` / `next_state` / `segment_state` 均接受）；
顺应性等全部上下文都在状态内，无需重复传。

段内阀流量策略二选一：

1. **匀速降到指定非负值**：`target_flow`（别名 `target` / `end_flow` /
   `flow_end` / `final_flow` / `qv_end` / `flow` 等），有限且 `≥ 0`。
   流量从**段初值**线性插值到该值（端点精确）；目标等于段初值即等价保持。
2. **保持段初值**：`hold: true`（或 `hold_flow` / `keep_flow` 为真，或
   `mode`/`flow_mode`/`policy` 取 `"hold"`/`"keep"`/`"constant"`）。
   未给目标也未给保持标志时，默认按保持原流量处理。

时长字段：`duration`（秒，如 `0.5`、`0.25`、`1.625`）；也可直接给整数
单位 `duration_units`（别名 `units` / `steps` / `n`，单位为 `1/128`）。

请求示例（两段复现“0.5 匀速关尽后保持到 4”，`C=0.5`）：

```bash
# 第一段：0 -> 0.5，流量 1 -> 0
curl -s -X POST http://localhost:8000/water-hammer/segment \
  -H 'Content-Type: application/json' \
  -d '{"compliance":0.5,"duration":0.5,"target_flow":0}' > seg1.json

# 第二段：0.5 -> 4，保持段初流量 0。
# 状态令牌约 171 KiB，请勿直接拼进 curl 的 -d 命令行参数（单参数有长度
# 上限）；先用 Python 生成请求体文件，再用 --data-binary @file 发送。
python3 -I -c "import json; s=json.load(open('seg1.json'))['state']; \
json.dump({'state':s,'duration':3.5,'hold':True}, open('seg2_req.json','w'))"
curl -s -X POST http://localhost:8000/water-hammer/segment \
  -H 'Content-Type: application/json' --data-binary @seg2_req.json \
  > seg2.json
```

Python（urllib/requests）直接把令牌放进 JSON body 则无此限制，
`app/test_segment_api.py` 即为该用法的完整可运行示例。CLI 续算同样建议用
`--state-file state.b64` 或 `--state -`（从标准输入读取令牌）。

响应关键字段（时间均为**从全局原点累计**的时刻，段首到段末每隔 `1/128`
一个点，含两端，故一段 `n` 个单位返回 `n+1` 个采样）：

| 字段 | 含义 |
|---|---|
| `times` | 累计时刻数组（如第二段为 `0.5, 0.5+1/128, …, 4`） |
| `pressure` | 各时刻阀前相对压力 `h(1,t)` |
| `volume_change` | 蓄液量变化 `V(t)=C·h`（拆下蓄能器时全 0） |
| `valve_flow` | 各采样时刻的阀流量 `qv(t)`（附加便于台架核对） |
| `state`（及 `state_token`/`checkpoint`/`next_state`） | 段末自包含状态令牌，供下一段/换进程续算 |
| `segment_index` | 段序号（首段为 1，随状态递增） |
| `start_time` / `end_time` / `duration` | 本段累计起止与时长 |
| `flow_start` / `flow_end` / `flow_policy` | 段初/段末阀流量与策略（`ramp`/`hold`） |
| `sample_count` | 本段采样数（整数） |
| `state_decoded_bytes` / `state_token_length` / `state_limit_bytes` | 状态尺寸与 256 KiB 上限 |
| `end_pressure` / `final_pressure` | 段末压力 |

错误约定：JSON 非法、缺少时长、时长不是 `1/128` 正整数倍、累计超过 16、
`compliance` 越界、目标流量为负、缺少 `compliance` 且无 `state`、状态
截断/损坏/版本不符等，均返回 **400** 与 `{"error": "..."}`（状态类错误
同样是 4xx）。

也支持 `GET /water-hammer/segment?duration=...&hold=true&state=...`
（状态较长时建议用 POST JSON；query 中的 Base64 需按 URL 规则编码）。

### 台架直接链接 C++ 求解器

- C++：`#include "waterhammer.h"`，使用 `wh::runFirstSegment` /
  `wh::runContinuation` / `wh::simulateOriginal`（见 `app/cpp/test_core.cpp`）。
- C ABI（`libwaterhammer.so` / `.a`）：

  ```c
  char* wh_segment_json(const char* request_json, int* http_status);
  char* wh_full_json(const char* request_json, int* http_status);
  void  wh_free(void*);
  const char* wh_version(void);
  ```

  入参/出参即 HTTP 同款 JSON；返回字符串用 `wh_free` 释放。
  链接示例与完整三链验收见 `app/cpp/link_check.c`（`make linkcheck`）；
  Python `ctypes` 调用见 `app/test_segment_api.py` 的
  `CABIlinkTests`。

## 验收基准（容差均为 0.002）

原接口 `tc = 0.5`（C++ 与 Python 参考逐点差约 `1e-15` 量级）：

| 情形 | `h(t=1)` | `h(t=4)` |
|---|---|---|
| `C = 0.5` | 0.767444（基准 0.76746） | −0.722456（基准 −0.72249） |
| `C = 0`（拆下） | 1.000000 | −1.000000 |
| `C = 1e-6` vs `C = 0` | 逐点最大偏差约 `8e-6` | |

**分段等价性**：`C=0.5`，首段 `0.5` 内流量 `1→0` 匀速关尽，第二段
`3.5` 保持 0 到 `t=4`；拼接 513 点与原 `/water-hammer?closure_time=0.5&compliance=0.5`
逐点比较，最大差 **0.0**（同一递推的断点环形延迟线写法，位级一致）。

**拆下蓄能器分支**（`C=0`）：首段 `0.25` 流量降到 `0.5`；第二段 `0.25`
在 `t=0.5` 时**关尽**（`0.5→0`）或**保持 0.5**；之后各自固定流量
保持到 `t=2.125`（第三段 `1.625` hold）：

| 分支 | `h(0.25)` | `h(0.5)` | `h(2.125)` 实测 | 要求 |
|---|---|---|---|---|
| 0.5 时关尽，之后 qv=0 | 0.5 | 1.0 | **0.500000** | 0.5 ± 0.002 |
| 0.5 时保持 0.5，之后 qv=0.5 | 0.5 | 0.5 | **0.000000** | 0 ± 0.002 |

该结果已通过 HTTP 分段接口、全新进程的 `water-hammer-cli` 链、以及
C ABI 链接程序三条路径分别验证；状态令牌经 Base64/CRC 编解码往返，
截断令牌全部被拒绝。

## 测试

```bash
# C++ 原生验收（79 项：基准数值、分段等价、2.125 双分支、状态尺寸/截断、
# 校验、C ABI）
make -C app/cpp test

# C 链接台架检查
make -C app/cpp linkcheck CC=gcc

# Python 端到端：会自行编译/启动 C++ 服务（端口 18011）、驱动 CLI 新进程
# 与 ctypes 调用，并以 app/solver.py 为预言机
python3 -I app/test_segment_api.py -v

# 原 Python 参考实现的 13 项测试仍然保留并通过
python3 -I -m unittest discover -s app -p 'test_*.py' -v
```

`app/test_solver.py` 校验 Python 数值基准与输出网格；`app/test_api.py`
校验原 Python HTTP 服务；`app/test_segment_api.py` 覆盖 C++ 服务的
`/water-hammer` 兼容性、分段 API 全部验收场景、跨进程 CLI 续算与状态
鲁棒性。
