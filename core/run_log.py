"""Run data logging in the format agreed in the Munroe Chamber Integration Report (test plan).

One CSV file per run. The file has three parts:

1. A header block of '#' lines: run ID, test ID (T01-T04), condition set, operator, mode,
   start time, software revision, the recipe in force and a channel map that ties every
   column to its test-plan ID, instrument and unit.
2. The data table: one row per chamber pressure reading (about every 200 ms), with
   elapsed time, timestamps, cycle/stage, every channel, and an 'event' column that
   carries commands sent, stage changes, aborts and operator notes since the last row.
3. A footer block of '#' lines: end time, end reason and row count.

Read it back with  pandas.read_csv(path, comment="#")  or open it in Excel.
No Qt imports here, so the format can be tested on its own.
"""

import csv
import datetime as _dt
import os
import re
import time

FORMAT_VERSION = "1"
TEST_IDS = ["T01", "T02", "T03", "T04", "Other"]

# column, test-plan ID, description, instrument / source, unit
CHANNELS = [
    ("P1_pressure_bar", "P1", "Chamber pressure", "Omega PXM409-3.5BAUSBH (PC USB)", "bar"),
    ("P1_sensor_reply", "P1", "Raw transmitter reply", "Omega PXM409-3.5BAUSBH", "text"),
    ("VP_vacuum_pump", "VP", "Vacuum pump state", "Arduino D7 (command echo)", "0/1"),
    ("C1_coolant_pump", "C1", "Coolant pump state", "Arduino D2 relay (command echo)", "0/1"),
    ("V1_valve_cmd_pct", "V1", "Proportional valve command (no position feedback)",
     "GP8302 DAC", "%"),
    ("S1_half_bridge", "S1", "Half-bridge power state", "Arduino D8 (command echo)", "0/1"),
    ("S1_gate_hz", "S1", "Gate frequency set by firmware timer (not measured)", "Arduino D9",
     "Hz"),
    ("F1_inlet_flow_slm", "F1", "Inlet air flow, Air calibration", "Sensirion SFM4300-50-P",
     "slm"),
    ("TIN_inlet_temp_C", "TIN", "Inlet gas temperature", "Sensirion SFM4300-50-P", "degC"),
    ("HIN_inlet_rh_pct", "HIN", "Inlet relative humidity", "Sensylink CHT832X", "%RH"),
    ("HIN_sensor_temp_C", "HIN", "Humidity sensor temperature", "Sensylink CHT832X", "degC"),
    ("T1_chamber_temp_C", "T1", "Chamber front corner", "K-type via MCP96L01 (I2C 0x60, 80 ms)", "degC"),
    ("T2_chamber_temp_C", "T2", "Middle near sample position", "K-type via MCP96L01 (I2C 0x61, 80 ms)",
     "degC"),
    ("T3_chamber_temp_C", "T3", "Third chamber location", "K-type via MCP96L01 (I2C 0x62, 80 ms)",
     "degC"),
]
LEAD_COLUMNS = ["elapsed_s", "time_iso", "epoch_s", "run_id", "cycle", "state"]
COLUMNS = LEAD_COLUMNS + [c[0] for c in CHANNELS] + ["event"]

NOT_MEASURED = ("coolant temperature/flow/pressure; SBD voltage/current/power; "
                "valve position; ambient pressure; pressure at the inlet sensors")


def safe_name(text):
    """Letters, digits, '-' and '_' only, for use in a file name."""
    return re.sub(r"[^A-Za-z0-9_-]+", "-", text.strip()).strip("-") or "run"


def make_run_id(test_id, when=None):
    when = when or time.localtime()
    return f"{safe_name(test_id)}-{time.strftime('%Y%m%d-%H%M%S', when)}"


def software_revision(app_dir):
    """Git commit of the app folder ('unknown' if not a git checkout). Reads .git directly."""
    git = os.path.join(app_dir, ".git")
    try:
        head = open(os.path.join(git, "HEAD")).read().strip()
        if not head.startswith("ref:"):
            return head[:12]
        ref = head[4:].strip()
        path = os.path.join(git, *ref.split("/"))
        if os.path.exists(path):
            return f"{ref.split('/')[-1]}@{open(path).read().strip()[:12]}"
        for line in open(os.path.join(git, "packed-refs")):
            if line.strip().endswith(" " + ref):
                return f"{ref.split('/')[-1]}@{line.split()[0][:12]}"
    except OSError:
        pass
    return "unknown"


def _iso(t):
    return _dt.datetime.fromtimestamp(t).astimezone().isoformat(timespec="milliseconds")


def _fmt(v, nd=None):
    if v is None or v == "":
        return ""
    if nd is not None:
        try:
            return f"{float(v):.{nd}f}"
        except (TypeError, ValueError):
            return str(v)
    return v


class RunLogger:
    """Writes one run file. Call open(), then row() for each sample, event() at any time,
    and close() at the end."""

    def __init__(self):
        self.fh = None
        self.writer = None
        self.path = None
        self.run_id = None
        self.rows = 0
        self.t0 = 0.0
        self._events = []

    @property
    def active(self):
        return self.fh is not None

    def open(self, folder, meta, recipe, sensor_settings=None, now=None):
        """meta keys: test_id, condition_set, operator, mode, software. Returns the path."""
        now = now or time.time()
        test_id = meta.get("test_id") or "Other"
        self.run_id = make_run_id(test_id, time.localtime(now))
        os.makedirs(folder, exist_ok=True)
        cond = safe_name(meta.get("condition_set", ""))
        name = self.run_id + (f"_{cond}" if meta.get("condition_set", "").strip() else "")
        path = os.path.join(folder, name + ".csv")
        n = 2
        while os.path.exists(path):
            path = os.path.join(folder, f"{name}_{n}.csv")
            n += 1
        self.fh = open(path, "w", newline="", encoding="utf-8")
        self.writer = csv.writer(self.fh)
        self.path, self.t0, self.rows, self._events = path, now, 0, []

        def h(*cells):
            self.writer.writerow(["# " + str(cells[0])] + list(cells[1:]))

        h("Munroe Chamber run log", f"format v{FORMAT_VERSION}")
        h("run_id", self.run_id)
        h("test_id", test_id)
        h("condition_set", meta.get("condition_set", ""))
        h("operator", meta.get("operator", ""))
        h("mode", meta.get("mode", ""))
        h("started", _iso(now))
        h("software", meta.get("software", ""))
        h("chamber_load", "empty (unloaded)")
        h("not_measured", NOT_MEASURED)
        for k, v in recipe.items():
            h(f"recipe.{k}", v)
        for k, v in (sensor_settings or {}).items():
            h(f"setting.{k}", v)
        h("channel", "plan_id", "description", "instrument", "unit")
        for col, pid, desc, inst, unit in CHANNELS:
            h(col, pid, desc, inst, unit)
        self.writer.writerow(COLUMNS)
        self.fh.flush()
        return path

    def event(self, text):
        if self.active:
            self._events.append(str(text))

    def row(self, now, cycle, state, pressure_bar, reply, data, inlet, chamber):
        """data: the board's latest DATA dict. inlet: [flow, inlet_temp, rh, rh_sensor_temp];
        chamber: [T1, T2, T3]. Blank strings for readings that are off or faulted."""
        if not self.active:
            return
        d = data or {}
        state_vals = [d.get("PUMP"), d.get("COOLANT"), d.get("VALVE"), d.get("BRIDGE"),
                      d.get("AFREQ")]
        pump, cool, valve, bridge, gate = state_vals
        self.writer.writerow(
            [f"{now - self.t0:.3f}", _iso(now), f"{now:.3f}", self.run_id, cycle, state,
             _fmt(pressure_bar, 5), reply,
             "" if pump is None else int(pump), "" if cool is None else int(cool),
             _fmt(valve, 1), "" if bridge is None else int(bridge), _fmt(gate, 1)]
            + [_fmt(inlet[0], 3), _fmt(inlet[1], 2), _fmt(inlet[2], 2), _fmt(inlet[3], 2)]
            + [_fmt(v, 2) for v in chamber]
            + ["; ".join(self._events)])
        self._events = []
        self.rows += 1
        if self.rows % 25 == 0:
            self.fh.flush()

    def close(self, reason="", now=None):
        if not self.active:
            return None
        now = now or time.time()
        if self._events:   # events after the last sample still reach the file
            self.writer.writerow([f"{now - self.t0:.3f}", _iso(now), f"{now:.3f}", self.run_id,
                                  "", "", "", ""] + [""] * (len(COLUMNS) - 9)
                                 + ["; ".join(self._events)])
            self._events = []
        self.writer.writerow(["# ended", _iso(now)])
        self.writer.writerow(["# end_reason", reason])
        self.writer.writerow(["# data_rows", self.rows])
        self.fh.close()
        path, self.fh, self.writer = self.path, None, None
        return path
