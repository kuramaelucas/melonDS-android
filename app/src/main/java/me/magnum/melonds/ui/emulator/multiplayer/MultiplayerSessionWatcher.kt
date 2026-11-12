package me.magnum.melonds.ui.emulator.multiplayer

import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import me.magnum.melonds.MelonEmulator
import me.magnum.melonds.domain.model.multiplayer.MultiplayerPlayer
import kotlin.time.Duration
import kotlin.time.Duration.Companion.seconds

/**
 * Watches the multiplayer session while a game is running, reporting when remote players join or leave it.
 */
class MultiplayerSessionWatcher(
    private val pollInterval: Duration = 2.seconds,
    private val playersProvider: () -> List<MultiplayerPlayer>? = ::getConnectedRemotePlayers,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
) {

    sealed class Event {
        data class PlayerJoined(val name: String) : Event()
        data class PlayerLeft(val name: String) : Event()
    }

    /**
     * Polls the session until cancelled, calling [onEvent] for every change. Players that are already connected when watching
     * starts are not reported.
     */
    suspend fun watch(onEvent: (Event) -> Unit) {
        var previousPlayers: List<String>? = null
        while (true) {
            val players = withContext(ioDispatcher) { playersProvider() }?.map { it.name }
            // Without a session, forget the previous players, so that a new session doesn't report them as having left
            if (players == null) {
                previousPlayers = null
            } else {
                previousPlayers?.let { previous -> diff(previous, players).forEach(onEvent) }
                previousPlayers = players
            }
            delay(pollInterval)
        }
    }

    companion object {
        /**
         * Computes the changes between two lists of player names. Names are not unique, so they are compared as multisets.
         */
        fun diff(previous: List<String>, current: List<String>): List<Event> {
            val remaining = previous.toMutableList()
            val joined = current.filter { !remaining.remove(it) }
            return joined.map { Event.PlayerJoined(it) } + remaining.map { Event.PlayerLeft(it) }
        }

        /**
         * @return The connected remote players, or null if there's no active session
         */
        private fun getConnectedRemotePlayers(): List<MultiplayerPlayer>? {
            if (!MelonEmulator.multiplayerIsActive()) return null

            return MelonEmulator.multiplayerGetPlayers()
                .mapNotNull { MultiplayerPlayer.parse(it) }
                .filter { !it.isLocalPlayer && it.isConnected }
        }
    }
}
