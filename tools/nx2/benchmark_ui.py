#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

"""PySide6 launcher and results viewer for NX2 benchmarks."""

import argparse
import json
import os
from pathlib import Path
import sys
from datetime import datetime

from PySide6.QtCore import QProcess, QSettings, Qt, QUrl
from PySide6.QtGui import QDesktopServices
from PySide6.QtMultimedia import QAudioOutput, QMediaPlayer
from PySide6.QtMultimediaWidgets import QVideoWidget
from PySide6.QtWidgets import (
    QApplication, QFileDialog, QFormLayout, QHBoxLayout, QLabel, QLineEdit, QListWidget,
    QListWidgetItem, QMainWindow, QPlainTextEdit, QPushButton, QSlider,
    QSpinBox, QSplitter, QTabWidget, QTreeWidget, QTreeWidgetItem, QVBoxLayout, QWidget,
)

# Python -I omits the script directory; load the runner from this checkout.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from benchmark import ROOT, load_suite, source_path


ROLE = Qt.ItemDataRole.UserRole
CHECKED = Qt.CheckState.Checked
UNCHECKED = Qt.CheckState.Unchecked
EXAMPLE = Path(__file__).resolve().parent / "benchmarks/example.json"


def existing_saves(nand, program):
    root = nand / "user/save"
    base = f"{int(program, 16) & ~0xff:016X}"
    paths = [
        *root.glob(f"0000000000000000/*/{program.upper()}"),
        *root.glob(f"account/*/{base}/0"),
        root / "device" / base / "0",
    ]
    return sorted(path for path in paths if path.is_dir() and any(path.iterdir()))


class BenchmarkWindow(QMainWindow):
    def __init__(self, manifest):
        super().__init__()
        self.setWindowTitle("Eglantine NX2 Benchmarks")
        self.resize(1100, 770)
        self.settings = QSettings("Eglantine", "NX2 Benchmarks")
        self.manifest_override = manifest
        self.output = None
        self.closing = False

        self.process = QProcess(self)
        self.process.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)
        self.process.readyReadStandardOutput.connect(self.read_log)
        self.process.finished.connect(self.finished)
        self.process.errorOccurred.connect(self.process_error)

        self.tabs = QTabWidget()
        self.setCentralWidget(self.tabs)
        self.build_setup()
        self.build_results()
        self.reload_suite()
        self.refresh_results()

    def path_picker(self, form, label, key, default, files=False):
        entry = QLineEdit(str(self.settings.value(key, str(default or ""))))
        browse = QPushButton("Browse…")
        row = QHBoxLayout()
        row.addWidget(entry)
        row.addWidget(browse)
        form.addRow(label, row)

        def choose():
            path = (QFileDialog.getOpenFileName(self, label, entry.text())[0] if files else
                    QFileDialog.getExistingDirectory(self, label, entry.text()))
            if path:
                entry.setText(path)
                entry.editingFinished.emit()

        browse.clicked.connect(choose)
        entry.editingFinished.connect(lambda: self.settings.setValue(key, entry.text().strip()))
        return entry

    def build_setup(self):
        self.setup = QWidget()
        layout = QVBoxLayout(self.setup)
        form = QFormLayout()
        layout.addLayout(form)
        home = Path.home()
        data_home = Path(os.environ.get("XDG_DATA_HOME") or home / ".local/share")
        self.manifest = self.path_picker(form, "Benchmark suite", "manifest", EXAMPLE, files=True)
        if self.manifest_override:
            self.manifest.setText(str(self.manifest_override))
        games_default = home / "Nextcloud/SwitchGames"
        self.games = self.path_picker(form, "Games directory", "games",
                                      games_default if games_default.is_dir() else None)
        self.data = self.path_picker(form, "Eglantine data directory", "data", data_home / "eglantine")
        self.binary = self.path_picker(form, "SDL executable", "binary", ROOT / "build/bin/eden-cli",
                                       files=True)
        self.results = self.path_picker(form, "Results directory", "results", home / "eglantine-benchmarks")
        self.results.editingFinished.connect(self.refresh_results)
        self.repeats = QSpinBox()
        self.repeats.setRange(1, 100)
        self.video_fps = QSpinBox()
        self.video_fps.setRange(1, 60)
        self.video_fps.setValue(30)
        options = QHBoxLayout()
        options.addWidget(QLabel("Repeats per case and variant"))
        options.addWidget(self.repeats)
        options.addWidget(QLabel("Video FPS"))
        options.addWidget(self.video_fps)
        options.addStretch()
        layout.addLayout(options)

        split = QSplitter()
        self.routes = QTreeWidget()
        self.routes.setHeaderLabels(["Game / benchmark route", "Save or starting scene"])
        self.routes.setColumnWidth(0, 300)
        split.addWidget(self.routes)
        details = QWidget()
        detail_layout = QVBoxLayout(details)
        detail_layout.addWidget(QLabel("Available NAND saves for the selected game"))
        self.saves = QListWidget()
        self.saves.setAlternatingRowColors(True)
        self.saves.itemActivated.connect(lambda item: self.open_path(item.data(ROLE)))
        self.routes.currentItemChanged.connect(self.show_saves)
        detail_layout.addWidget(self.saves)
        detail_layout.addWidget(QLabel("Graphics variants"))
        self.variants = QListWidget()
        detail_layout.addWidget(self.variants)
        split.addWidget(details)
        split.setSizes([650, 400])
        layout.addWidget(split, 1)

        buttons = QHBoxLayout()
        self.reload = QPushButton("Reload suite and saves")
        self.reload.clicked.connect(self.reload_suite)
        self.run = QPushButton("Run selected benchmarks")
        self.run.clicked.connect(self.start)
        layout.addLayout(buttons)
        buttons.addWidget(self.reload)
        buttons.addStretch()
        self.count = QLabel()
        buttons.addWidget(self.count)
        buttons.addWidget(self.run)
        self.routes.itemChanged.connect(self.update_count)
        self.variants.itemChanged.connect(self.update_count)
        self.repeats.valueChanged.connect(self.update_count)
        self.manifest.editingFinished.connect(self.reload_suite)
        self.games.editingFinished.connect(lambda: self.reload_suite(keep_selection=True))
        self.data.editingFinished.connect(lambda: self.show_saves(self.routes.currentItem()))
        self.tabs.addTab(self.setup, "Setup")

    def build_results(self):
        widget = QWidget()
        layout = QVBoxLayout(widget)
        tools = QHBoxLayout()
        refresh = QPushButton("Refresh recordings")
        refresh.clicked.connect(self.refresh_results)
        open_folder = QPushButton("Open results folder")
        open_folder.clicked.connect(self.open_results_folder)
        self.cancel = QPushButton("Stop benchmark")
        self.cancel.setEnabled(False)
        self.cancel.clicked.connect(self.stop)
        tools.addWidget(refresh)
        tools.addWidget(open_folder)
        tools.addStretch()
        tools.addWidget(self.cancel)
        layout.addLayout(tools)

        self.recordings = QTreeWidget()
        self.recordings.setHeaderLabels(["Suite / case / variant", "Status", "Presents/s"])
        self.recordings.setColumnWidth(0, 390)
        video = QVideoWidget()
        self.player = QMediaPlayer(self)
        self.audio = QAudioOutput(self)
        self.player.setAudioOutput(self.audio)
        self.player.setVideoOutput(video)
        split = QSplitter()
        split.addWidget(self.recordings)
        split.addWidget(video)
        split.setSizes([450, 600])
        layout.addWidget(split, 1)
        controls = QHBoxLayout()
        self.play = QPushButton("Play")
        self.play.clicked.connect(self.toggle_playback)
        self.seek = QSlider(Qt.Orientation.Horizontal)
        self.seek.sliderMoved.connect(self.player.setPosition)
        self.player.durationChanged.connect(lambda duration: self.seek.setRange(0, duration))
        self.player.positionChanged.connect(self.seek.setValue)
        self.player.playbackStateChanged.connect(
            lambda state: self.play.setText("Pause" if state == QMediaPlayer.PlayingState else "Play"))
        self.player.errorOccurred.connect(lambda _error, message: self.statusBar().showMessage(message))
        self.external = QPushButton("Open video externally")
        self.external.clicked.connect(lambda: self.open_path(self.path_for_selection("run.mp4")))
        self.comparison = QPushButton("Open comparison CSV")
        self.comparison.clicked.connect(lambda: self.open_path(self.path_for_selection("comparison.csv")))
        self.log_button = QPushButton("Open trial log")
        self.log_button.clicked.connect(lambda: self.open_path(self.path_for_selection("emulator.log")))
        for control in (self.play, self.seek, self.external, self.comparison, self.log_button):
            controls.addWidget(control)
        self.seek.setEnabled(False)
        self.recordings.currentItemChanged.connect(self.select_recording)
        self.recordings.itemActivated.connect(self.play_recording)
        layout.addLayout(controls)
        self.log = QPlainTextEdit()
        self.log.setReadOnly(True)
        self.log.setMaximumBlockCount(3000)
        self.log.setMaximumHeight(155)
        layout.addWidget(self.log)
        self.tabs.addTab(widget, "Results")
        self.select_recording(None)

    def selected(self):
        cases = []
        for index in range(self.routes.topLevelItemCount()):
            game = self.routes.topLevelItem(index)
            for number in range(game.childCount()):
                item = game.child(number)
                if item.checkState(0) == CHECKED and item.flags() & Qt.ItemFlag.ItemIsEnabled:
                    cases.append(item.data(0, ROLE))
        variants = [self.variants.item(index).data(ROLE) for index in range(self.variants.count())
                    if self.variants.item(index).checkState() == CHECKED]
        return cases, variants

    def reload_suite(self, keep_selection=False):
        previous_cases, previous_variants = self.selected() if keep_selection else ([], [])
        self.routes.clear()
        self.variants.clear()
        try:
            manifest = Path(self.manifest.text().strip()).expanduser().resolve()
            suite, cases, variants = load_suite(manifest, None, None, include_disabled=True)
            self.repeats.setValue(self.repeats.value() if keep_selection else suite.get("repeats", 1))
            game_root = Path(self.games.text().strip()).expanduser() if self.games.text().strip() else manifest.parent
            games = {}
            for case in cases.values():
                key = case["program_id"].upper()
                path = source_path(game_root, case["game"])
                game = games.get(key)
                if game is None:
                    game = QTreeWidgetItem(self.routes, [case.get("title", path.stem), key])
                    game.setData(0, ROLE, key)
                    game.setFlags(game.flags() | Qt.ItemFlag.ItemIsAutoTristate)
                    game.setCheckState(0, UNCHECKED)
                    games[key] = game
                name = case["id"]
                description = case.get("expected_scene", "")
                item = QTreeWidgetItem(game, [name, description])
                item.setData(0, ROLE, name)
                item.setToolTip(0, str(path))
                item.setToolTip(1, description)
                if not path.exists():
                    item.setText(1, "Game file missing")
                    item.setFlags(item.flags() & ~Qt.ItemFlag.ItemIsEnabled)
                enabled = name in previous_cases if keep_selection else case.get("enabled", True)
                item.setCheckState(0, CHECKED if enabled and path.exists() else UNCHECKED)
            for name, variant in variants.items():
                item = QListWidgetItem(f"{name} ({variant['gpu']})", self.variants)
                item.setData(ROLE, name)
                item.setCheckState(CHECKED if not keep_selection or name in previous_variants else UNCHECKED)
            self.routes.expandAll()
            if self.routes.topLevelItemCount():
                self.routes.setCurrentItem(self.routes.topLevelItem(0))
            self.statusBar().clearMessage()
        except (OSError, ValueError, TypeError, KeyError) as error:
            self.statusBar().showMessage(f"Could not load suite: {error}")
        self.update_count()

    def show_saves(self, item, _previous=None):
        self.saves.clear()
        if item is None:
            return
        game = item.parent() or item
        nand = Path(self.data.text().strip()).expanduser() / "nand"
        try:
            saves = existing_saves(nand, game.data(0, ROLE))
            for path in saves:
                entry = QListWidgetItem(str(path.relative_to(nand)), self.saves)
                entry.setToolTip(str(path))
                entry.setData(ROLE, path)
                for slot in sorted(path.glob("slot_*")):
                    if slot.is_dir() and any(slot.iterdir()):
                        entry = QListWidgetItem(f"    {slot.name}", self.saves)
                        entry.setData(ROLE, slot)
            if not saves:
                self.saves.addItem("No saves found in this NAND.")
        except OSError as error:
            self.saves.addItem(str(error))

    def update_count(self, *_):
        cases, variants = self.selected()
        trials = len(cases) * len(variants) * self.repeats.value()
        self.count.setText(f"{len(cases)} cases × {len(variants)} variants × {self.repeats.value()} = {trials} trials")
        self.run.setEnabled(bool(trials) and self.process.state() == QProcess.NotRunning)

    def start(self):
        cases, variants = self.selected()
        if not cases or not variants:
            return
        if not all(entry.text().strip() for entry in (self.manifest, self.binary, self.data, self.results)):
            self.statusBar().showMessage("Set the suite, emulator executable, data and results paths.")
            return
        stem = datetime.now().strftime("%Y-%m-%d_%H-%M-%S_%f")
        self.output = Path(self.results.text().strip()).expanduser().resolve() / stem
        args = ["-I", "-B", str(EXAMPLE.parents[1] / "benchmark.py"),
                str(Path(self.manifest.text().strip()).expanduser()),
                "--binary", str(Path(self.binary.text().strip()).expanduser()),
                "--data-dir", str(Path(self.data.text().strip()).expanduser()), "--output", str(self.output),
                "--repeats", str(self.repeats.value()), "--video-fps", str(self.video_fps.value())]
        if self.games.text().strip():
            args.extend(["--games-dir", str(Path(self.games.text().strip()).expanduser())])
        for option, values in (("--case", cases), ("--variant", variants)):
            for value in values:
                args.extend((option, value))
        self.log.clear()
        self.player.stop()
        self.setup.setEnabled(False)
        self.cancel.setEnabled(True)
        self.tabs.setCurrentIndex(1)
        self.statusBar().showMessage("Benchmark running…")
        self.process.start(sys.executable, args)

    def read_log(self):
        text = self.process.readAllStandardOutput().data().decode(errors="replace").rstrip()
        if text:
            self.log.appendPlainText(text)

    def stop(self):
        if self.process.state() != QProcess.NotRunning:
            self.cancel.setEnabled(False)
            self.statusBar().showMessage("Stopping benchmark and closing its emulator…")
            self.process.terminate()

    def process_error(self, error):
        if error == QProcess.ProcessError.FailedToStart:
            self.log.appendPlainText(self.process.errorString())
            self.finished(1)

    def finished(self, exit_code, _status=None):
        self.read_log()
        self.setup.setEnabled(True)
        self.cancel.setEnabled(False)
        self.update_count()
        self.refresh_results()
        self.statusBar().showMessage({0: "Benchmark complete", 130: "Benchmark stopped"}.get(
            exit_code, "Benchmark ended with errors. See the run and trial logs."))
        if self.closing:
            self.close()

    def refresh_results(self):
        selected = self.recordings.currentItem()
        selected_path = selected.data(0, ROLE) if selected else None
        self.recordings.clear()
        root = Path(self.results.text().strip()).expanduser().resolve()
        manifests = sorted(root.glob("*/trials.json"), reverse=True)
        if (root / "trials.json").is_file():
            manifests.insert(0, root / "trials.json")
        newest_video = None
        for manifest in manifests:
            try:
                trials = json.loads(manifest.read_text())
            except (OSError, ValueError):
                continue
            suite = QTreeWidgetItem(self.recordings, [manifest.parent.name])
            suite.setData(0, ROLE, manifest.parent)
            for trial in trials:
                name = f"{trial['case']} / {trial['variant']} / #{trial['repeat']}"
                fps = trial.get("result", {}).get("presents_per_second")
                item = QTreeWidgetItem(suite, [name, trial["status"], f"{fps:.2f}" if fps else ""])
                path = manifest.parent / trial["directory"]
                item.setData(0, ROLE, path)
                item.setToolTip(1, trial.get("error", ""))
                if newest_video is None and (path / "run.mp4").is_file():
                    newest_video = item
                if path == selected_path:
                    self.recordings.setCurrentItem(item)
            suite.setExpanded(True)
        if self.recordings.currentItem() is None and newest_video:
            self.recordings.setCurrentItem(newest_video)

    def path_for_selection(self, filename):
        item = self.recordings.currentItem()
        if filename == "comparison.csv" and item and item.parent():
            item = item.parent()
        return item.data(0, ROLE) / filename if item else None

    def open_results_folder(self):
        comparison = self.path_for_selection("comparison.csv")
        self.open_path(comparison.parent if comparison else self.output or self.results.text())

    def select_recording(self, _item, _previous=None):
        path = self.path_for_selection("run.mp4")
        playable = bool(path and path.is_file())
        self.player.setSource(QUrl.fromLocalFile(str(path)) if playable else QUrl())
        self.play.setEnabled(playable)
        self.external.setEnabled(playable)
        self.seek.setEnabled(playable)
        for filename, button in (("comparison.csv", self.comparison), ("emulator.log", self.log_button)):
            path = self.path_for_selection(filename)
            button.setEnabled(bool(path and path.is_file()))

    def play_recording(self, _item, _column):
        if self.play.isEnabled():
            self.player.play()

    def toggle_playback(self):
        if self.player.playbackState() == QMediaPlayer.PlayingState:
            self.player.pause()
        else:
            self.player.play()

    def open_path(self, path):
        if not path or not Path(path).exists():
            self.statusBar().showMessage("This file or folder is not available.")
            return
        if not QDesktopServices.openUrl(QUrl.fromLocalFile(str(Path(path).resolve()))):
            self.statusBar().showMessage(f"Could not open {path}")

    def closeEvent(self, event):
        if self.process.state() != QProcess.NotRunning:
            self.closing = True
            self.stop()
            event.ignore()
        else:
            super().closeEvent(event)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, nargs="?")
    args = parser.parse_args()
    app = QApplication(sys.argv[:1])
    window = BenchmarkWindow(args.manifest)
    window.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
