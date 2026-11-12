package me.magnum.melonds

import me.magnum.melonds.domain.model.multiplayer.DiscoveredMultiplayerSession
import me.magnum.melonds.domain.model.multiplayer.MultiplayerPlayer
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class MultiplayerEntriesTest {

    @Test
    fun parsesRemoteHostPlayer() {
        val player = MultiplayerPlayer.parse("Alice|2|35|0")

        assertEquals(MultiplayerPlayer("Alice", MultiplayerPlayer.Status.HOST, 35, false), player)
        assertTrue(player!!.isConnected)
    }

    @Test
    fun parsesLocalPlayer() {
        val player = MultiplayerPlayer.parse("Me|1|0|1")!!

        assertTrue(player.isLocalPlayer)
        assertEquals(MultiplayerPlayer.Status.CLIENT, player.status)
    }

    @Test
    fun connectingAndDisconnectedPlayersAreNotConnected() {
        assertFalse(MultiplayerPlayer.parse("Bob|3|0|0")!!.isConnected)
        assertFalse(MultiplayerPlayer.parse("Bob|4|0|0")!!.isConnected)
    }

    @Test
    fun playerNameMayContainSeparator() {
        val player = MultiplayerPlayer.parse("A|B||1|12|0")!!

        assertEquals("A|B|", player.name)
        assertEquals(MultiplayerPlayer.Status.CLIENT, player.status)
        assertEquals(12, player.ping)
    }

    @Test
    fun emptyPlayerNameIsAllowed() {
        assertEquals("", MultiplayerPlayer.parse("|2|5|0")!!.name)
    }

    @Test
    fun unknownStatusAndInvalidPingAreTolerated() {
        val player = MultiplayerPlayer.parse("Bob|9|abc|0")!!

        assertEquals(MultiplayerPlayer.Status.UNKNOWN, player.status)
        assertEquals(0, player.ping)
        assertFalse(player.isConnected)
    }

    @Test
    fun malformedPlayerEntryIsRejected() {
        assertNull(MultiplayerPlayer.parse(""))
        assertNull(MultiplayerPlayer.parse("Alice|2|35"))
    }

    @Test
    fun parsesDiscoveredSession() {
        val session = DiscoveredMultiplayerSession.parse("192.168.0.10|Alice's game|1|2")

        assertEquals(DiscoveredMultiplayerSession("192.168.0.10", "Alice's game", 1, 2), session)
    }

    @Test
    fun sessionNameMayContainSeparator() {
        val session = DiscoveredMultiplayerSession.parse("10.0.0.2|a|b|1|2")!!

        assertEquals("a|b", session.name)
        assertEquals(1, session.players)
        assertEquals(2, session.maxPlayers)
    }

    @Test
    fun malformedSessionEntryIsRejected() {
        assertNull(DiscoveredMultiplayerSession.parse("10.0.0.2|name|1"))
        assertNull(DiscoveredMultiplayerSession.parse("|name|1|2"))
    }
}
