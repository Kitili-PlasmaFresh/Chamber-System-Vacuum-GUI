"""Run data files: the test-plan CSV format, manual Start/Stop logging and automated runs
(headless, simulator ports)."""

import csv
import time

import pytest

from core.run_log import CHANNELS, COLUMNS, RunLogger

FAST_RECIPE = dict(target_cycles="1", target_pressure="0.6", evac_wait="0.2", evac_timeout="30",
                   target_freq="20000", ramp_start="1000", ramp_step="0", ramp_interval="20",
                   treat_time="0.5", vent_valve="30", ambient_pressure="1.013", ambient_tol="0.2",
                   vent_wait="0.2", vent_timeout="30")


def read(path):
    lines = open(path, encoding="utf-8").read().splitlines()
    header = {r[0][2:]: r[1:] for r in csv.reader(l for l in lines if l.startswith("#"))}
    rows = list(csv.DictReader(l for l in lines if not l.startswith("#")))
    return header, rows


def test_format_header_rows_and_footer(tmp_path):
    log = RunLogger()
    t = time.time()
    path = log.open(str(tmp_path), dict(test_id="T03", condition_set="vent 20%", operator="KL",
                                        mode="Manual", software="x"),
                    {"target_pressure": "0.4"}, {"sensor_unit": "bar"}, now=t)
    assert path.endswith("_vent-20.csv") and "T03-" in path
    log.event("> VALVE 20.0")
    log.row(t + 0.2, "", "MANUAL", 0.41234567, "0.4123",
            dict(PUMP=1, COOLANT=1, VALVE=20.0, BRIDGE=0, AFREQ=0.0),
            [12.3456, 22.8, 45.1, 22.9], [25.0, "", 24.5])
    log.row(t + 0.4, "", "MANUAL", 0.42, "0.42", {}, ["", "", "", ""], ["", "", ""])
    log.event("note: done")
    log.close("Stopped by operator", now=t + 1)

    header, rows = read(path)
    assert header["test_id"] == ["T03"] and header["operator"] == ["KL"]
    assert header["recipe.target_pressure"] == ["0.4"]
    assert header["P1_pressure_bar"][0] == "P1" and header["T3_chamber_temp_C"][0] == "T3"
    assert header["end_reason"] == ["Stopped by operator"] and header["data_rows"] == ["2"]
    assert list(rows[0]) == COLUMNS and len(COLUMNS) == 6 + len(CHANNELS) + 1
    r = rows[0]
    assert r["elapsed_s"] == "0.200" and r["P1_pressure_bar"] == "0.41235"
    assert r["V1_valve_cmd_pct"] == "20.0" and r["F1_inlet_flow_slm"] == "12.346"
    assert r["T2_chamber_temp_C"] == "" and r["event"] == "> VALVE 20.0"
    assert rows[1]["event"] == "" and rows[1]["VP_vacuum_pump"] == ""
    assert rows[2]["event"] == "note: done"          # trailing event row before the footer


@pytest.fixture
def win(qapp, isolated, tmp_path):
    from gui.main_window import App
    from core.config import SIM_PORT
    w = App()
    w.show()
    w.log_dir_edit.setText(str(tmp_path / "logs"))
    for k, v in FAST_RECIPE.items():
        w.fields[k][0].setText(v)
    w.port_box.setCurrentText(SIM_PORT)
    w.sensor_port_box.setCurrentText(SIM_PORT)
    w.toggle_connection()
    w.toggle_sensor()
    assert pump(qapp, 5, lambda: w.pressure() is not None and w.data)
    yield w
    w.run_log.close("test end")
    w.link.close()
    w.sensor.close()
    w.hide()


def pump(qapp, seconds, until=None):
    end = time.time() + seconds
    while time.time() < end:
        qapp.processEvents()
        if until is not None and until():
            return True
        time.sleep(0.005)
    return until is None


def test_manual_logging_button(qapp, win, isolated):
    win.log_test.setCurrentText("T02")
    win.man_log_btn.click()
    assert win.run_log.active and win.log_btn.text().endswith("Stop logging")
    assert not win.log_test.isEnabled()
    win.coolant_btn.click()
    win.note_edit.setText("no tube movement")
    win.note_btn.click()
    assert pump(qapp, 1.0, lambda: win.run_log.rows >= 3)
    path = win.run_log.path
    win.log_btn.click()
    assert not win.run_log.active and win.log_test.isEnabled()
    header, rows = read(path)
    assert header["mode"] == ["Manual"] and header["test_id"] == ["T02"]
    events = " | ".join(r["event"] for r in rows)
    assert "> COOLANT ON" in events and "note: no tube movement" in events
    assert {r["state"] for r in rows} == {"MANUAL"}
    assert isolated == []


def test_automated_run_logs_and_closes(qapp, win, isolated):
    win.csv_chk.setChecked(True)
    win.log_test.setCurrentText("T01")
    win.start_run()
    assert win.run_log.active and win.log_owner == "Automated"
    assert not win.log_btn.isEnabled()
    path = win.run_log.path
    assert pump(qapp, 60, lambda: not win.armed)
    assert not win.run_log.active
    header, rows = read(path)
    assert header["mode"] == ["Automated"] and header["end_reason"][0].startswith("Treatment complete")
    states = {r["state"] for r in rows}
    assert {"EVACUATE", "PLASMA", "VENT"} <= states
    events = " | ".join(r["event"] for r in rows)
    assert "stage PLASMA" in events and "> BRIDGE ON" in events
    assert all(r["cycle"] == "1" for r in rows if r["state"] not in ("", "IDLE"))
    assert isolated == []


def test_manual_log_spans_an_automated_run(qapp, win, isolated):
    win.toggle_manual_log()
    pump(qapp, 0.5)
    win.start_run()
    assert win.log_owner == "Manual"
    assert pump(qapp, 60, lambda: not win.armed)
    assert win.run_log.active                      # manual log stays open after the run
    assert pump(qapp, 1.0, lambda: False) is False  # a few manual rows after the run
    path = win.run_log.path
    win.toggle_manual_log()
    _h, rows = read(path)
    events = " | ".join(r["event"] for r in rows)
    assert "Automated run started" in events and "Automated run ended" in events
    assert {"MANUAL", "PLASMA"} <= {r["state"] for r in rows}
