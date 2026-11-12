package me.magnum.melonds.domain.model.multiplayer

/**
 * A player in the current multiplayer session.
 */
data class MultiplayerPlayer(
    val name: String,
    val status: Status,
    val ping: Int,
    val isLocalPlayer: Boolean,
) {

    enum class Status {
        CLIENT,
        HOST,
        CONNECTING,
        DISCONNECTED,
        UNKNOWN;

        companion object {
            fun fromNativeValue(value: Int?): Status {
                return when (value) {
                    1 -> CLIENT
                    2 -> HOST
                    3 -> CONNECTING
                    4 -> DISCONNECTED
                    else -> UNKNOWN
                }
            }
        }
    }

    val isConnected get() = status == Status.CLIENT || status == Status.HOST

    companion object {
        /**
         * Parses an entry returned by the native layer, in the format `<name>|<status>|<ping>|<is local player>`. The name is
         * chosen by remote players, so it may contain the separator itself. Because of that, the fixed fields are read from the
         * end of the entry.
         */
        fun parse(entry: String): MultiplayerPlayer? {
            val parts = entry.split('|')
            if (parts.size < 4) return null

            val fixedFields = parts.takeLast(3)
            return MultiplayerPlayer(
                name = parts.dropLast(3).joinToString("|"),
                status = Status.fromNativeValue(fixedFields[0].toIntOrNull()),
                ping = fixedFields[1].toIntOrNull() ?: 0,
                isLocalPlayer = fixedFields[2] == "1",
            )
        }
    }
}

/**
 * A multiplayer session found in the local network.
 */
data class DiscoveredMultiplayerSession(
    val address: String,
    val name: String,
    val players: Int,
    val maxPlayers: Int,
) {

    companion object {
        /**
         * Parses an entry returned by the native layer, in the format `<address>|<session name>|<players>|<max players>`. The
         * session name is chosen by the host, so it may contain the separator itself.
         */
        fun parse(entry: String): DiscoveredMultiplayerSession? {
            val parts = entry.split('|')
            if (parts.size < 4) return null

            val address = parts.first()
            if (address.isEmpty()) return null

            return DiscoveredMultiplayerSession(
                address = address,
                name = parts.subList(1, parts.size - 2).joinToString("|"),
                players = parts[parts.size - 2].toIntOrNull() ?: 0,
                maxPlayers = parts[parts.size - 1].toIntOrNull() ?: 0,
            )
        }
    }
}
