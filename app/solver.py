"""Dimensionless 1-D linear water-hammer solver (method of characteristics).

Model (all quantities dimensionless; pipe length L, area A, liquid density rho
and wave speed a all equal to 1; friction neglected):

    continuity :  dh/dt + dv/dx = 0
    momentum   :  dv/dt + dh/dx = 0

where h is the relative pressure at the upstream reservoir level and v is the
volumetric flow in the +x direction (toward the valve).

Boundary conditions
-------------------
* Upstream reservoir (x = 0): constant pressure, h(0, t) = 0.
* Initial state: h = 0, v = 1 everywhere.
* Valve (x = L = 1): its flow qv(t) decreases linearly from 1 to 0 over the
  closure time tc, then stays zero.
* Accumulator (optional), compliance C: its stored-liquid volume change is
    V(t) = C h(1, t),  V(0) = 0.
  Both charging (h > 0) and discharging (h < 0) enter the pipe-end flow
  balance:
    v(1, t) = qv(t) + dV/dt = qv(t) + C dh(1, t)/dt.
  C = 0 means the accumulator is removed.

Riemann invariants
------------------
    J+ = h + v  is constant along dx/dt = +1
    J- = h - v  is constant along dx/dt = -1

The reservoir reflects a wave with a sign flip, so an invariant leaving the
valve at time u returns (after the round trip 2L/a = 2) as
    jp(t) = -J-(t - 2) = -(h(t-2) - v(t-2)).
The valve boundary then gives the local ODE
    h + C h' = jp(t) - (qv(t) - 1),
integrated with a backward-Euler step (exact for C = 0), which is unconditionally
stable.  An internal step of 1/8192 keeps discretisation error well below the
required 0.002 tolerance; results are reported on the requested 1/128 grid.
"""

T_END = 4.0
OUTPUT_DT = 1.0 / 128.0
INTERNAL_DT = 1.0 / 8192.0
SAMPLES = 513  # t = 0 .. 4 inclusive with step 1/128


def valve_flow(t: float, tc: float) -> float:
    """Linear valve closure: 1 -> 0 over [0, tc], zero afterwards."""
    if t <= 0.0:
        return 1.0
    if t >= tc:
        return 0.0
    return 1.0 - t / tc


def simulate(closure_time: float, compliance: float,
             internal_dt: float = INTERNAL_DT,
             t_end: float = T_END):
    """Run the water-hammer trial calculation.

    Parameters
    ----------
    closure_time : valve closure duration tc, 0.25 <= tc <= 1.
    compliance   : accumulator compliance C in [1e-6, 1]; 0 removes it.

    Returns
    -------
    dict with keys:
      times                 : list of 513 time points (0 .. 4, step 1/128)
      pressure              : valve relative pressure h(1, t) at those times
      volume_change         : accumulator stored-volume change V(t) = C h
      max_pressure_reading  : max |h| over the whole simulated window
      peak_pressure         : max h (largest positive relative pressure)
    """
    tc = float(closure_time)
    c = float(compliance)

    n_steps = round(t_end / internal_dt)
    lag = round(2.0 / internal_dt)  # round-trip travel time 2L/a = 2

    # Ring-buffer history of the valve pressure h and incoming invariant jp,
    # indexed by step number; only values 2 seconds old are ever recalled.
    h_hist = [0.0] * (n_steps + 1)
    jp_hist = [0.0] * (n_steps + 1)

    h_prev = 0.0
    for k in range(1, n_steps + 1):
        t = k * internal_dt
        if k >= lag:
            # reflected invariant returning from the reservoir
            j_minus_old = 2.0 * h_hist[k - lag] - jp_hist[k - lag]
            jp = -j_minus_old
        else:
            jp = 0.0  # pipe initially uniform: no wave reaches the valve yet
        jp_hist[k] = jp

        # valve boundary: h + C h' = jp - (qv - 1)
        rhs = jp - (valve_flow(t, tc) - 1.0)
        if c > 0.0:
            h_new = (c * h_prev + internal_dt * rhs) / (c + internal_dt)
        else:
            h_new = rhs
        h_hist[k] = h_new
        h_prev = h_new

    stride = round(OUTPUT_DT / internal_dt)
    times = [k * OUTPUT_DT for k in range(SAMPLES)]
    pressure = [h_hist[k * stride] for k in range(SAMPLES)]
    volume_change = [c * h for h in pressure]
    max_abs = max(abs(h) for h in pressure)
    peak = max(pressure)

    return {
        "times": times,
        "pressure": pressure,
        "volume_change": volume_change,
        "max_pressure_reading": max_abs,
        "peak_pressure": peak,
    }
