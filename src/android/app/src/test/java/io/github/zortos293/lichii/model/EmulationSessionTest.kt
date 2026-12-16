// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import io.github.zortos293.lichii.features.input.GameplayInput
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.junit.Assert.assertEquals
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class EmulationSessionTest {
    private val model = EmulationViewModel(GameplayInput({ _, _, _, _ -> }, { _, _, _, _ -> }))
    private val game = Game(path = "test.nro")

    @Test
    fun replacingSurfaceDuringLoadKeepsOriginalWorkerBeforeStartedCallback() {
        val loading = CountDownLatch(1)
        val release = CountDownLatch(1)
        val session = EmulationSession(game, false) { _, _, _ ->
            loading.countDown()
            release.await(5, TimeUnit.SECONDS)
        }
        model.session = session
        val surfaces = mutableListOf<Int>()
        session.onSurfaceReady { surfaces.add(1) }
        val worker = requireNotNull(session.worker)
        try {
            assertTrue(loading.await(5, TimeUnit.SECONDS))
            val restored = requireNotNull(model.session)
            restored.onSurfaceReady { surfaces.add(2) }
            assertSame(worker, restored.worker)
            assertEquals(listOf(1, 2), surfaces)
        } finally {
            release.countDown()
            worker.join()
        }
    }

    @Test
    fun onlyProgramChangeOrNewLaunchStartsAnotherWorker() {
        val calls = mutableListOf<Pair<Int, Boolean>>()
        fun launch() = EmulationSession(game, false) { _, index, frontend ->
            calls.add(index to frontend)
        }
        val session = launch()
        session.onSurfaceReady {}
        requireNotNull(session.worker).join()
        session.onSurfaceReady {}
        session.changeProgram(0)
        requireNotNull(session.worker).join()
        val next = launch()
        next.onSurfaceReady {}
        requireNotNull(next.worker).join()
        assertEquals(listOf(0 to true, 0 to false, 0 to true), calls)
    }
}
