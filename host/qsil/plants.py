"""Plant models for closed-loop runs.

Each plant exposes:
    sensors(t)              -> dict of signals the controller may read
    advance(outputs, dt)    -> integrate one fixed step using controller outputs
    states()                -> dict of internal values worth logging
    event(name, value)      -> scenario-driven change (e.g. road grade)

Models use textbook equations only.
"""
from __future__ import annotations

import math

G = 9.81


class Vehicle:
    """Longitudinal dynamics of a single-speed electric vehicle.

    m dv/dt = F_motor - F_aero - F_roll - F_grade
      F_motor = T * ratio * eta / r_wheel
      F_aero  = 0.5 * rho * CdA * v^2
      F_roll  = c_rr * m * g * cos(theta)
      F_grade = m * g * sin(theta),  theta = atan(grade)
    """

    defaults = dict(mass=1800.0, r_wheel=0.33, ratio=9.0, eta=0.92,
                    cda=0.62, rho=1.2, c_rr=0.010, v0=0.0, grade=0.0)

    def __init__(self, **params):
        p = dict(self.defaults)
        unknown = set(params) - set(p)
        if unknown:
            raise ValueError(f"unknown vehicle parameters: {sorted(unknown)}")
        p.update(params)
        self.p = p
        self.v = float(p["v0"])
        self.x = 0.0
        self.grade = float(p["grade"])
        self.f_motor = 0.0

    def event(self, name: str, value: float) -> None:
        if name == "grade":
            self.grade = float(value)
        else:
            raise ValueError(f"vehicle has no event '{name}'")

    def sensors(self, t: float) -> dict:
        return {"wheel_speed_l": self.v, "wheel_speed_r": self.v}

    def advance(self, outputs: dict, dt: float) -> None:
        p = self.p
        torque = outputs.get("torque_cmd", 0.0)
        if not math.isfinite(torque):  # NaN or infinity from a broken controller: treat as zero
            torque = 0.0
        theta = math.atan(self.grade)
        self.f_motor = torque * p["ratio"] * p["eta"] / p["r_wheel"]
        f_aero = 0.5 * p["rho"] * p["cda"] * self.v * abs(self.v)
        f_roll = p["c_rr"] * p["mass"] * G * math.cos(theta) if self.v > 0.01 else 0.0
        f_grade = p["mass"] * G * math.sin(theta)
        a = (self.f_motor - f_aero - f_roll - f_grade) / p["mass"]
        self.v = max(0.0, self.v + a * dt)
        self.x += self.v * dt

    def states(self) -> dict:
        return {"plant.v": self.v, "plant.x": self.x, "plant.grade": self.grade,
                "plant.f_motor": self.f_motor}


class BatteryThermal:
    """Lumped thermal model of a battery module with fan cooling.

    C dT/dt = P_heat - (h0 + h_fan * duty) * (T - T_amb)
    The thermistor follows the beta equation R = R0 * exp(B * (1/T - 1/T0)).
    Events: heat_w (heat input), t_amb (ambient), ntc_override (fixed
    resistance, e.g. 1e7 for an open circuit; 0 to clear).
    """

    defaults = dict(c_j_per_k=3000.0, h0=3.0, h_fan=60.0, t_amb=30.0, t0=30.0, heat_w=150.0,
                    r0=10000.0, beta=3950.0)

    def __init__(self, **params):
        p = dict(self.defaults)
        unknown = set(params) - set(p)
        if unknown:
            raise ValueError(f"unknown battery_thermal parameters: {sorted(unknown)}")
        p.update(params)
        self.p = p
        self.t = float(p["t0"])
        self.heat = float(p["heat_w"])
        self.t_amb = float(p["t_amb"])
        self.ntc_override = 0.0

    def event(self, name: str, value: float) -> None:
        if name == "heat_w":
            self.heat = float(value)
        elif name == "t_amb":
            self.t_amb = float(value)
        elif name == "ntc_override":
            self.ntc_override = float(value)
        else:
            raise ValueError(f"battery_thermal has no event '{name}'")

    def sensors(self, t: float) -> dict:
        if self.ntc_override > 0.0:
            r = self.ntc_override
        else:
            tk = self.t + 273.15
            r = self.p["r0"] * math.exp(self.p["beta"] * (1.0 / tk - 1.0 / 298.15))
        return {"ntc_r": r}

    def advance(self, outputs: dict, dt: float) -> None:
        duty = outputs.get("fan_duty", 0.0)
        if duty != duty:
            duty = 0.0
        duty = min(1.0, max(0.0, duty))
        p = self.p
        q_out = (p["h0"] + p["h_fan"] * duty) * (self.t - self.t_amb)
        self.t += (self.heat - q_out) / p["c_j_per_k"] * dt

    def states(self) -> dict:
        return {"plant.t": self.t, "plant.heat_w": self.heat}


PLANTS = {"vehicle": Vehicle, "battery_thermal": BatteryThermal}


def load_plant(model: str):
    """Return the plant class for a scenario's [plant] model.

    Built-in names are "vehicle" and "battery_thermal". Any other plant can be
    given as "package.module:ClassName" (importable from the current directory
    or PYTHONPATH). A plant class needs: __init__(**params), event(name, value),
    sensors(t) -> dict of controller inputs, advance(outputs, dt), states() ->
    dict of values to record.
    """
    if model in PLANTS:
        return PLANTS[model]
    if ":" in model:
        import importlib
        mod, _, cls = model.partition(":")
        try:
            return getattr(importlib.import_module(mod), cls)
        except (ImportError, AttributeError) as e:
            raise ValueError(f"cannot load plant {model!r}: {e}") from e
    raise KeyError(f"unknown plant model '{model}': use one of {sorted(PLANTS)} or 'module:Class'")
