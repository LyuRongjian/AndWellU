package dev.andwellu.emulator.common.settings
import kotlinx.serialization.Serializable

enum class GamePadPosition {
    ABOVE,
    BELOW,
    LEFT,
    RIGHT;

    fun isVertical() = this == ABOVE || this == BELOW
    fun appearsAfterTV() = this == BELOW || this == RIGHT
}

/**
 * How the GamePad (DRC) picture is arranged next to the TV picture while a game runs.
 * - EDGE_DRAWER: TV is full screen; the GamePad collapses into a handle on the right edge
 *   and slides out as a 16:9 drawer on demand.
 * - DIAGONAL_SPLIT: TV at the top-left, GamePad at the bottom-right, both 16:9 and never overlapping.
 * The legacy [GamePadPosition] / PadAppearance position values are kept in storage but are not
 * used by either layout.
 */
@Serializable
enum class GamePadLayoutMode {
    EDGE_DRAWER,
    DIAGONAL_SPLIT,
}

/** Screen corner the GamePad picture is docked to in the diagonal split layout. */
@Serializable
enum class GamePadCorner {
    TOP_LEFT,
    TOP_RIGHT,
    BOTTOM_LEFT,
    BOTTOM_RIGHT,
}

/** Screen edge the GamePad drawer slides out from in the EDGE_DRAWER layout. */
@Serializable
enum class GamePadDrawerSide {
    LEFT,
    RIGHT,
}
