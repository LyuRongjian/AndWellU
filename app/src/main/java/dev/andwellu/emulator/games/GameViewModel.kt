package dev.andwellu.emulator.games

import androidx.lifecycle.ViewModel
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game

class GameViewModel(var game: Game? = null) : ViewModel()
