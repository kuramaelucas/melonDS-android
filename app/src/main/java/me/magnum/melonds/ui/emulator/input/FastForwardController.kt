package me.magnum.melonds.ui.emulator.input

import me.magnum.melonds.domain.model.FastForwardMode

/**
 * Tracks whether fast-forward is enabled based on the fast-forward button presses and the configured [FastForwardMode].
 *
 * @param modeProvider Provides the current mode. It's queried on every event, so mode changes apply immediately
 * @param onStateChanged Called whenever the state changes, to update the UI and the emulator
 */
class FastForwardController(
    private val modeProvider: () -> FastForwardMode,
    private val onStateChanged: (enabled: Boolean) -> Unit,
) {

    var isEnabled = false
        private set

    fun onButtonPressed() {
        val newState = when (modeProvider()) {
            FastForwardMode.TOGGLE -> !isEnabled
            FastForwardMode.HOLD -> true
        }
        setEnabled(newState)
    }

    fun onButtonReleased() {
        if (isEnabled && modeProvider() == FastForwardMode.HOLD) {
            setEnabled(false)
        }
    }

    /**
     * Disables fast-forward. Must be called when a new emulation session starts, since the emulator always starts with
     * fast-forward disabled.
     */
    fun reset() {
        setEnabled(false)
    }

    private fun setEnabled(enabled: Boolean) {
        if (enabled == isEnabled) return

        isEnabled = enabled
        onStateChanged(enabled)
    }
}
