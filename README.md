# 一维线性水锤试算 API

供水站关阀试验的无量纲一维线性水锤计算服务。基于**特征线法（Method of Characteristics, MOC）**，
忽略摩擦；管长、截面积、液体密度和波速均取 1，上游为恒压水库。

## 物理模型

- 控制方程（`h` 为相对压力，`v` 为沿管流向阀的流量）：

  ```
  ∂h/∂t + ∂v/∂x = 0      ∂v/∂t + ∂h/∂x = 0
  ```

- 初始条件：全管 `h = 0`、`v = 1`。
- 上游水库（x=0）：`h = 0`，波反射时压力反号。
- 阀（x=1）：阀流量 `qv(t)` 在关阀时长 `tc` 内由 1 匀速降到 0，之后保持 0。
- 蓄能器顺应性 `C`（`C = 0` 表示拆下）：蓄液量变化 `V(t) = C · h(1,t)`，
  收液与返液均计入管末流量平衡：

  ```
  v(1,t) = qv(t) + dV/dt = qv(t) + C · dh(1,t)/dt
  ```

- 黎曼不变量 `J+ = h+v`、`J− = h−v` 沿特征线保持不变；水库端往返时间为 `2L/a = 2`，
  阀端边界构成局部 ODE `h + C·h′ = jp(t) − (qv−1)`，采用无条件稳定的向后欧拉格式求解。
- 内部积分步长 `1/8192`（离散误差远小于 0.002 容差），按要求在 `t = 0…4`、
  间隔 `1/128` 的 513 个时刻输出。

## 启动（Docker Compose）

```bash
docker compose up --build
# 服务监听 http://localhost:8000
```

服务仅依赖 Python 标准库，镜像内无需 pip 安装第三方包。

## 接口

### `GET /health`
健康检查。

### `GET /`
返回服务说明、输入取值范围与输出格式。

### `GET|POST /water-hammer`

输入参数（JSON body 或 query string）：

| 参数 | 含义 | 范围 |
|---|---|---|
| `closure_time` | 关阀时长 `tc` | 0.25 ～ 1 |
| `compliance` | 蓄能器顺应性 `C` | 1e-6 ～ 1；`0` 表示拆下蓄能器 |

返回：

| 字段 | 含义 |
|---|---|
| `times` | 513 个时刻，0 ～ 4，步长 1/128 |
| `pressure` | 阀前相对压力 `h(1,t)` |
| `volume_change` | 蓄液量变化 `V(t) = C·h`（拆下时全为 0） |
| `max_pressure_reading` | 时间窗内相对压力的最大读数 `max|h|` |
| `peak_pressure` | 最大正相对压力 `max h` |
| `accumulator_installed` | 蓄能器是否安装 |

### 示例

```bash
curl "http://localhost:8000/water-hammer?closure_time=0.5&compliance=0.5"

curl -X POST http://localhost:8000/water-hammer \
  -H 'Content-Type: application/json' \
  -d '{"closure_time": 0.5, "compliance": 0}'
```

## 验收基准（tc = 0.5）

| 情形 | h(t=1) | h(t=4) |
|---|---|---|
| C = 0.5 | 0.76744（基准 0.76746） | −0.72246（基准 −0.72249） |
| C = 0（拆下） | 1.00000 | −1.00000 |

绝对误差均 < 0.002；`C = 1e-6` 与拆下情形的压力曲线逐点最大偏差约 8e-6（要求 ≤ 0.002）。

## 测试

```bash
python3 -m unittest discover -s app -p 'test_*.py' -v
```

- `app/test_solver.py`：数值基准、输出网格、蓄液量关系、逐点偏差等验收项；
- `app/test_api.py`：基于真实 HTTP 服务的端到端接口测试（含参数校验 400）。
