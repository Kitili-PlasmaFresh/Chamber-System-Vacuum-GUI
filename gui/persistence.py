"""Files on disk: monroe_settings.json and the run data files (format in core/run_log.py)."""

import json

from PyQt6.QtWidgets import QFileDialog, QMessageBox

from core.config import (APP_DIR, DEFAULT_LOG_DIR, KPA_PER_BAR, PRESSURE_FIELDS, SENSOR_DEFAULTS,
                         SETTINGS_FILE)
from core.run_log import software_revision


class PersistenceMixin:
    """Methods moved verbatim from the original App class."""

    def _load_settings(self):
        try:
            with open(SETTINGS_FILE) as fh:
                saved = json.load(fh)
        except (OSError, ValueError):
            return
        if saved.get("pressure_unit") != "bar":
            # saved before the GUI switched from kPa to bar: convert the pressure fields
            for key in PRESSURE_FIELDS:
                try:
                    saved[key] = f"{float(saved[key]) / KPA_PER_BAR:g}"
                except (KeyError, ValueError):
                    pass
        for key, (edit, *_rest) in self.fields.items():
            if key in saved:
                edit.setText(str(saved[key]))
        self.vent_override.setChecked(bool(saved.get("vent_override", False)))
        self.cycles = int(saved.get("cycles_done", 0))
        self._apply_sensor_defaults({k: saved[k] for k in SENSOR_DEFAULTS if k in saved})
        self._saved_sensor_port = saved.get("sensor_port", "")
        self._saved_board_port = saved.get("board_port", "")
        # "inlet_monitoring" is the key used before the chamber thermocouples were added
        monitoring = saved.get("sensor_monitoring", saved.get("inlet_monitoring"))
        self.sensors_tab.set_state(monitoring)
        self.chamber_tab.set_state(monitoring)
        log = saved.get("logging", {})
        if log.get("test_id") in [self.log_test.itemText(i) for i in range(self.log_test.count())]:
            self.log_test.setCurrentText(log["test_id"])
        self.log_cond.setText(log.get("condition_set", ""))
        self.log_operator.setText(log.get("operator", ""))
        self.log_dir_edit.setText(log.get("folder", ""))
        self.csv_chk.setChecked(bool(log.get("record_runs", False)))

    def _save_settings(self):
        out = {k: v[0].text() for k, v in self.fields.items()}
        out["pressure_unit"] = "bar"
        out["vent_override"] = self.vent_override.isChecked()
        out["cycles_done"] = self.cycles
        out.update(sensor_baud=self.s_baud.currentText(), sensor_cmd=self.s_cmd.text(),
                   sensor_eol=self.s_eol.currentText(), sensor_unit=self.s_unit.currentText(),
                   sensor_poll_ms=self.s_poll.value(), sensor_port=self.sensor_port_box.currentText(),
                   board_port=self.port_box.currentText(),
                   sensor_monitoring={**self.sensors_tab.get_state(), **self.chamber_tab.get_state()},
                   logging=dict(test_id=self.log_test.currentText(), condition_set=self.log_cond.text(),
                                operator=self.log_operator.text(), folder=self.log_dir_edit.text(),
                                record_runs=self.csv_chk.isChecked()))
        try:
            with open(SETTINGS_FILE, "w") as fh:
                json.dump(out, fh, indent=2)
        except OSError as exc:
            self.append_log(f"! could not save settings: {exc}")

    # ------------------------------------------------------ run data logging
    def _log_folder(self):
        return self.log_dir_edit.text().strip() or DEFAULT_LOG_DIR

    def _open_csv(self, mode):
        """Open a run file in the test-plan format. mode is "Automated" or "Manual"."""
        recipe = {k: v[0].text() for k, v in self.fields.items()}
        recipe["vent_override"] = self.vent_override.isChecked()
        recipe["cycles_done_before_start"] = self.cycles
        sensor = dict(sensor_unit=self.s_unit.currentText(), sensor_poll_ms=self.s_poll.value(),
                      sensor_port=self.sensor_port_box.currentText(),
                      board_port=self.port_box.currentText(),
                      monitoring=", ".join(f"{k}={'on' if v else 'off'}" for k, v in
                                          {**self.sensors_tab.get_state(),
                                           **self.chamber_tab.get_state()}.items()))
        meta = dict(test_id=self.log_test.currentText(), condition_set=self.log_cond.text(),
                    operator=self.log_operator.text(), mode=mode,
                    software=f"Monroe Controller GUI {software_revision(APP_DIR)}")
        try:
            path = self.run_log.open(self._log_folder(), meta, recipe, sensor)
        except OSError as exc:
            QMessageBox.warning(self, "Data logging", f"Could not create the log file:\n{exc}")
            return False
        self.log_owner = mode
        self.append_log(f"Recording ({mode.lower()}) to {path}")
        self._save_settings()
        self._update_log_locks()
        self._show_log_status()
        return True

    def _close_csv(self, reason="", force=False):
        """Close the run file. A manual log stays open when an automated run ends, unless forced."""
        if not self.run_log.active:
            return
        if self.log_owner == "Manual" and not force:
            self.run_log.event(f"Automated run ended: {reason}")
            return
        path = self.run_log.close(reason)
        self.log_owner = None
        self.append_log(f"Recording saved: {path}")
        self._update_log_locks()
        self._show_log_status(saved=path)

    def toggle_manual_log(self):
        if self.run_log.active:
            self._close_csv("Stopped by operator", force=True)
            return
        if self.pressure() is None:
            QMessageBox.warning(self, "Data logging", "Rows are written on each pressure reading. "
                                "Connect the pressure sensor before starting a log.")
            return
        self._open_csv("Manual")

    def add_log_note(self):
        text = self.note_edit.text().strip()
        if not text:
            return
        if not self.run_log.active:
            QMessageBox.information(self, "Data logging", "Start logging first.")
            return
        self.run_log.event(f"note: {text}")
        self.append_log(f"note: {text}")
        self.note_edit.clear()

    def browse_log_dir(self):
        path = QFileDialog.getExistingDirectory(self, "Folder for run data", self._log_folder())
        if path:
            self.log_dir_edit.setText(path)
            self._save_settings()

    def _update_log_locks(self):
        active = self.run_log.active
        for w in (self.log_test, self.log_cond, self.log_operator, self.log_dir_edit,
                  self.log_dir_btn):
            w.setEnabled(not active)
        for b in (self.log_btn, self.man_log_btn):
            b.setText("■  Stop logging" if active else "●  Start logging")
            b.setEnabled(not self.armed)
        self.note_btn.setEnabled(active)

    def _show_log_status(self, saved=None):
        if self.run_log.active:
            text = (f"Logging ({self.log_owner.lower()}): {self.run_log.run_id} · "
                    f"{self.run_log.rows} rows\n{self.run_log.path}")
            style = "color: #2e7d32; font-weight: bold;"
        elif saved:
            text, style = f"Saved: {saved}", "color: gray;"
        else:
            return
        for lbl in (self.log_status, self.run_log_lbl):
            lbl.setText(text)
            lbl.setStyleSheet(style)
