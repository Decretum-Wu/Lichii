// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import androidx.annotation.MainThread
import io.github.zortos293.lichii.NativeLibrary

@MainThread
internal class EmulationSession(
    val game: Game,
    val useCustom: Boolean,
    private val run: (String, Int, Boolean) -> Unit = { path, index, frontend ->
        NativeLibrary.run(path, index, frontend)
    }
) {
    var worker: Thread? = null
        private set
    private var stopping = false
    var isPaused = false
        private set
    val isRunning get() = worker != null && !isPaused && !stopping

    fun onSurfaceReady(bind: () -> Unit) {
        if (stopping || isPaused) return
        bind()
        if (worker == null) start(0, true)
    }

    fun changeProgram(programIndex: Int) {
        if (stopping) return
        worker?.join()
        start(programIndex, false)
    }

    private fun start(programIndex: Int, frontend: Boolean) {
        val thread = Thread({ run(game.path, programIndex, frontend) }, "NativeEmulation")
        worker = thread
        thread.start()
    }

    fun pause() {
        if (!isRunning) return
        NativeLibrary.pauseEmulation()
        NativeLibrary.playTimeManagerStop()
        isPaused = true
    }

    fun resume(bind: () -> Unit) {
        if (!isPaused || stopping) return
        bind()
        NativeLibrary.unpauseEmulation()
        NativeLibrary.playTimeManagerStart()
        isPaused = false
    }

    fun stop() {
        stopping = true
        NativeLibrary.stopEmulation()
    }
}
