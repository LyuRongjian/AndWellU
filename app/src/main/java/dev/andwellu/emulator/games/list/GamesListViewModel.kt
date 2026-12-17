package dev.andwellu.emulator.games.list

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import dev.andwellu.emulator.common.android.storage.DefaultGamesDirectory
import dev.andwellu.emulator.common.android.storage.PublicGameImportResult
import dev.andwellu.emulator.common.android.storage.PublicGameLibrary
import dev.andwellu.emulator.common.settings.AppSettings
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.settings.GameListStyle
import dev.andwellu.emulator.nativeinterface.NativeGameTitles
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import dev.andwellu.emulator.nativeinterface.NativeGraphicPacks
import dev.andwellu.emulator.nativeinterface.NativeSettings
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class GamesListViewModel : ViewModel() {
    private val dataStore: DataStore<AppSettings> = AppSettingsStore.dataStore
    private var gamePaths = NativeSettings.getGamesPaths().toSet()

    val gameListStyle: StateFlow<GameListStyle> = dataStore.data
        .map { it.guiSettings.gameListStyle }
        .stateIn(
            viewModelScope,
            SharingStarted.WhileSubscribed(5000),
            GameListStyle.LARGE,
        )

    fun setGameListStyle(style: GameListStyle) {
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(guiSettings = it.guiSettings.copy(gameListStyle = style))
            }
        }
    }

    private val _filterText = MutableStateFlow("")
    val filterText = _filterText.asStateFlow()
    fun setFilterText(filterText: String) {
        _filterText.value = filterText
    }

    private val _games = MutableStateFlow<Set<Game>>(emptySet())
    val games: StateFlow<List<Game>> = combine(_filterText, _games) { filter, games ->
        if (filter.isBlank()) {
            games
        } else {
            games.filter { it.name?.contains(filter, true) ?: false }
        }
    }.map {
        it.sorted()
    }.stateIn(
        viewModelScope,
        SharingStarted.WhileSubscribed(5000),
        emptyList()
    )

    init {
        NativeGameTitles.setGameTitleLoadedCallback(NativeGameTitles.GameTitleLoadedCallback { game: Game ->
            if (_games.value.any { it.titleId == game.titleId || it.path == game.path })
                return@GameTitleLoadedCallback

            _games.value += game
        })
        refreshGames()
    }

    fun removeShadersForGame(game: Game) {
        NativeGameTitles.removeShaderCacheFilesForTitle(game.titleId)
    }

    fun setGameTitleFavorite(game: Game, isFavorite: Boolean) {
        if (!_games.value.contains(game)) {
            return
        }
        NativeGameTitles.setGameTitleFavorite(game.titleId, isFavorite)
        _games.value = _games.value.toMutableSet().apply {
            remove(game)
            add(game.copy(isFavorite = isFavorite))
        }
    }

    override fun onCleared() {
        NativeGameTitles.setGameTitleLoadedCallback(null)
    }

    fun gamePathsHaveChanged(): Boolean {
        val newGamePaths = NativeSettings.getGamesPaths().toSet()
        if (newGamePaths != gamePaths) {
            gamePaths = newGamePaths
            return true
        }
        return false
    }

    fun refreshGames() {
        _games.value = emptySet()
        NativeGameTitles.reloadGameTitles()
    }

    suspend fun importGames(context: Context): PublicGameImportResult? {
        val result = withContext(Dispatchers.IO) {
            if (!DefaultGamesDirectory.ensure(context)) {
                null
            } else {
                PublicGameLibrary.prepare(context).also {
                    NativeGraphicPacks.refreshGraphicPacks()
                }
            }
        }
        if (result != null) {
            refreshGames()
        }
        return result
    }
}
