package me.magnum.melonds

import me.magnum.melonds.domain.model.FastForwardMode
import me.magnum.melonds.ui.emulator.input.FastForwardController
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FastForwardControllerTest {

    private var mode = FastForwardMode.TOGGLE
    private val notifiedStates = mutableListOf<Boolean>()
    private val controller = FastForwardController(
        modeProvider = { mode },
        onStateChanged = { notifiedStates.add(it) },
    )

    @Test
    fun toggleModeSwitchesOnEachPress() {
        controller.onButtonPressed()
        assertTrue(controller.isEnabled)

        controller.onButtonReleased()
        assertTrue(controller.isEnabled)

        controller.onButtonPressed()
        assertFalse(controller.isEnabled)
        assertEquals(listOf(true, false), notifiedStates)
    }

    @Test
    fun holdModeIsOnlyEnabledWhileHeld() {
        mode = FastForwardMode.HOLD

        controller.onButtonPressed()
        assertTrue(controller.isEnabled)

        controller.onButtonReleased()
        assertFalse(controller.isEnabled)
        assertEquals(listOf(true, false), notifiedStates)
    }

    @Test
    fun repeatedPressesInHoldModeOnlyNotifyOnce() {
        mode = FastForwardMode.HOLD

        controller.onButtonPressed()
        controller.onButtonPressed()

        assertEquals(listOf(true), notifiedStates)
    }

    @Test
    fun releaseWithoutPressDoesNothing() {
        mode = FastForwardMode.HOLD

        controller.onButtonReleased()

        assertFalse(controller.isEnabled)
        assertTrue(notifiedStates.isEmpty())
    }

    @Test
    fun switchingToToggleWhileHeldKeepsFastForwardEnabledOnRelease() {
        mode = FastForwardMode.HOLD
        controller.onButtonPressed()

        mode = FastForwardMode.TOGGLE
        controller.onButtonReleased()

        assertTrue(controller.isEnabled)
    }

    @Test
    fun resetDisablesFastForward() {
        controller.onButtonPressed()

        controller.reset()

        assertFalse(controller.isEnabled)
        assertEquals(listOf(true, false), notifiedStates)
    }

    @Test
    fun resetWhenDisabledDoesNotNotify() {
        controller.reset()

        assertTrue(notifiedStates.isEmpty())
    }
}
