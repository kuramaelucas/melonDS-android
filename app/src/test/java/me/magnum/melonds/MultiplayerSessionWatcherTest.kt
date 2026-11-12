package me.magnum.melonds

import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import me.magnum.melonds.domain.model.multiplayer.MultiplayerPlayer
import me.magnum.melonds.ui.emulator.multiplayer.MultiplayerSessionWatcher
import me.magnum.melonds.ui.emulator.multiplayer.MultiplayerSessionWatcher.Event
import org.junit.Assert.assertEquals
import org.junit.Test
import kotlin.time.Duration.Companion.seconds

class MultiplayerSessionWatcherTest {

    @Test
    fun diffReportsJoinedAndLeftPlayers() {
        val events = MultiplayerSessionWatcher.diff(listOf("Alice", "Bob"), listOf("Bob", "Carol"))

        assertEquals(listOf(Event.PlayerJoined("Carol"), Event.PlayerLeft("Alice")), events)
    }

    @Test
    fun diffHandlesDuplicateNames() {
        assertEquals(listOf(Event.PlayerJoined("Player")), MultiplayerSessionWatcher.diff(listOf("Player"), listOf("Player", "Player")))
        assertEquals(listOf(Event.PlayerLeft("Player")), MultiplayerSessionWatcher.diff(listOf("Player", "Player"), listOf("Player")))
    }

    @Test
    fun diffWithoutChangesIsEmpty() {
        assertEquals(emptyList<Event>(), MultiplayerSessionWatcher.diff(listOf("Alice"), listOf("Alice")))
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    @Test
    fun watchReportsOnlyChangesAfterTheFirstPoll() = runTest {
        val polls = ArrayDeque(
            listOf(
                players("Alice"),
                players("Alice", "Bob"),
                null, // Session ended
                players("Carol"),
                players(),
            )
        )
        val events = mutableListOf<Event>()
        val watcher = MultiplayerSessionWatcher(
            pollInterval = 1.seconds,
            playersProvider = { if (polls.isEmpty()) emptyList() else polls.removeFirst() },
            ioDispatcher = StandardTestDispatcher(testScheduler),
        )

        val job = launch { watcher.watch { events.add(it) } }
        repeat(5) {
            runCurrent()
            advanceTimeBy(1.seconds)
        }
        job.cancel()

        // Alice was already connected and Carol was there when the new session started, so neither is reported as joining
        assertEquals(listOf(Event.PlayerJoined("Bob"), Event.PlayerLeft("Carol")), events)
    }

    private fun players(vararg names: String) = names.map { MultiplayerPlayer(it, MultiplayerPlayer.Status.CLIENT, 0, false) }
}
