package dev.wellyou.emulator.games

import androidx.lifecycle.ViewModel
import dev.wellyou.emulator.nativeinterface.NativeGameTitles.Game

class GameViewModel(var game: Game? = null) : ViewModel()
