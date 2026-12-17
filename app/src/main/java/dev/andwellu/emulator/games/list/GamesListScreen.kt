@file:OptIn(
    ExperimentalMaterial3Api::class, ExperimentalFoundationApi::class,
)

package dev.andwellu.emulator.games.list

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.lazy.items as lazyColumnItems
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.pulltorefresh.PullToRefreshDefaults
import androidx.compose.material3.pulltorefresh.pullToRefresh
import androidx.compose.material3.pulltorefresh.rememberPullToRefreshState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.PlatformImeOptions
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.documentfile.provider.DocumentFile
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.android.storage.DefaultGamesDirectory
import dev.andwellu.emulator.common.android.storage.GamePackageImporter
import dev.andwellu.emulator.common.android.storage.PackageImportResult
import dev.andwellu.emulator.common.android.storage.PackageImportStatus
import dev.andwellu.emulator.common.android.storage.PackageKind
import dev.andwellu.emulator.common.settings.GameListStyle
import dev.andwellu.emulator.common.ui.components.MaterialButtonIconText
import dev.andwellu.emulator.common.ui.extensions.showMessage
import dev.andwellu.emulator.common.ui.localization.regionToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeActiveSettings
import dev.andwellu.emulator.nativeinterface.NativeGameTitles
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import dev.andwellu.emulator.provider.DocumentsProvider
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import androidx.compose.material3.DropdownMenuItem as MaterialDropdownMenuItem

@Composable
fun GamesListScreen(
    gamesListViewModel: GamesListViewModel = viewModel(),
    goToGameDetails: (Game) -> Unit,
    goToGameEditProfile: (Game) -> Unit,
    startGame: (Game) -> Unit,
    goToSettings: () -> Unit,
    goToControllerSettings: () -> Unit,
    goToTitleManager: () -> Unit,
    goToGraphicPacks: () -> Unit,
    goToAboutAndWellU: () -> Unit,
    tryCreateShortcut: (Game) -> Boolean,
) {
    val lifecycleOwner = LocalLifecycleOwner.current
    val lifecycleState by lifecycleOwner.lifecycle.currentStateFlow.collectAsStateWithLifecycle()
    val coroutineScope = rememberCoroutineScope()
    var refreshing by remember { mutableStateOf(false) }
    val snackbarHostState = remember { SnackbarHostState() }
    val gameSearchQuery by gamesListViewModel.filterText.collectAsStateWithLifecycle()
    val games by gamesListViewModel.games.collectAsStateWithLifecycle()
    val gameListStyle by gamesListViewModel.gameListStyle.collectAsStateWithLifecycle()
    val context = LocalContext.current

    var importDialogRequest by remember { mutableStateOf<PackageImportRequest?>(null) }
    var importingPackage by remember { mutableStateOf(false) }
    var gamePendingShaderRemoval by remember { mutableStateOf<Game?>(null) }
    var selectedTitleId by rememberSaveable { mutableStateOf<Long?>(null) }
    var libraryFilter by rememberSaveable { mutableStateOf(LibraryFilter.ALL) }

    val runPackageImport: (PackageImportRequest, PackageImportSource, Uri) -> Unit =
        { request, source, uri ->
            if (!importingPackage) {
                coroutineScope.launch {
                    importingPackage = true
                    val result = withContext(Dispatchers.IO) {
                        when (source) {
                            PackageImportSource.FOLDER -> GamePackageImporter.importFromTree(
                                context,
                                request.game,
                                request.kind,
                                uri,
                            )

                            PackageImportSource.ZIP -> GamePackageImporter.importFromZip(
                                context,
                                request.game,
                                request.kind,
                                uri,
                            )
                        }
                    }
                    if (result.status == PackageImportStatus.SUCCESS) {
                        gamesListViewModel.importGames(context)
                    }
                    importingPackage = false
                    snackbarHostState.showMessage(
                        coroutineScope,
                        packageImportResultMessage(result, request.kind),
                    )
                }
            }
        }

    val folderPickerLauncher =
        rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
            val request = importDialogRequest
            importDialogRequest = null
            if (request != null && uri != null) {
                runPackageImport(request, PackageImportSource.FOLDER, uri)
            }
        }

    val zipPickerLauncher =
        rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
            val request = importDialogRequest
            importDialogRequest = null
            if (request != null && uri != null) {
                runPackageImport(request, PackageImportSource.ZIP, uri)
            }
        }

    importDialogRequest?.let { request ->
        ImportPackageDialog(
            gameName = gameDisplayName(request.game),
            kind = request.kind,
            onDismiss = { importDialogRequest = null },
            onPickFolder = { folderPickerLauncher.launch(null) },
            onPickZip = { zipPickerLauncher.launch(arrayOf("*/*")) },
        )
    }

    gamePendingShaderRemoval?.let { game ->
        ShaderCachesConfirmationDialog(
            gameName = gameDisplayName(game),
            onDismissRequest = { gamePendingShaderRemoval = null },
            onConfirm = {
                gamesListViewModel.removeShadersForGame(game)
                gamePendingShaderRemoval = null
                snackbarHostState.showMessage(coroutineScope, tr("Shader caches removed"))
            },
        )
    }

    if (importingPackage) {
        AlertDialog(
            onDismissRequest = {},
            title = { Text(tr("Importing...")) },
            text = {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(24.dp),
                        strokeWidth = 2.dp,
                    )
                    Text(
                        modifier = Modifier.padding(start = 12.dp),
                        text = tr("Please wait"),
                    )
                }
            },
            confirmButton = {},
        )
    }

    val state = rememberPullToRefreshState()

    fun runImport(showResult: Boolean = true) {
        if (refreshing) {
            return
        }
        coroutineScope.launch {
            refreshing = true
            val result = gamesListViewModel.importGames(context)
            delay(500)
            refreshing = false
            if (!showResult) {
                return@launch
            }
            when {
                result == null -> snackbarHostState.showMessage(
                    coroutineScope,
                    tr("Grant file access permission first")
                )

                result.gameFolders == 0 -> snackbarHostState.showMessage(
                    coroutineScope,
                    tr("No games found in Download/AndWellU")
                )

                else -> snackbarHostState.showMessage(
                    coroutineScope,
                    tr(
                        "Import complete: {0} game folder(s), {1} patch(es)",
                        result.gameFolders,
                        result.graphicPacks,
                    )
                )
            }
        }
    }

    LaunchedEffect(lifecycleState) {
        if (lifecycleState == Lifecycle.State.RESUMED && gamesListViewModel.gamePathsHaveChanged()) {
            coroutineScope.launch {
                refreshing = true
                gamesListViewModel.importGames(context)
                delay(400)
                refreshing = false
            }
        }
    }

    DisposableEffect(lifecycleOwner) {
        onDispose {
            gamesListViewModel.setFilterText("")
        }
    }

    val actions = GameActions(
        startGame = startGame,
        setFavorite = gamesListViewModel::setGameTitleFavorite,
        editGameProfile = goToGameEditProfile,
        removeShaderCaches = { gamePendingShaderRemoval = it },
        aboutTitle = goToGameDetails,
        createShortcut = { game ->
            if (!tryCreateShortcut(game)) {
                snackbarHostState.showMessage(
                    coroutineScope,
                    tr("Couldn't create shortcut for game")
                )
            }
        },
        importUpdate = { importDialogRequest = PackageImportRequest(it, PackageKind.UPDATE) },
        importResourcePack = { importDialogRequest = PackageImportRequest(it, PackageKind.RESOURCE) },
    )

    val visibleGames = remember(games, libraryFilter) {
        when (libraryFilter) {
            LibraryFilter.ALL -> games
            LibraryFilter.FAVORITES -> games.filter { it.isFavorite }
            LibraryFilter.RECENT -> games
                .filter { lastPlayedKey(it) > 0 }
                .sortedByDescending { lastPlayedKey(it) }
        }
    }

    val heroGame = games.firstOrNull { it.titleId == selectedTitleId } ?: games.firstOrNull()

    Scaffold(
        snackbarHost = { SnackbarHost(hostState = snackbarHostState) },
        containerColor = MaterialTheme.colorScheme.background,
    ) { scaffoldPadding ->
        BoxWithConstraints(
            modifier = Modifier
                .padding(scaffoldPadding)
                .fillMaxSize()
                .pullToRefresh(
                    isRefreshing = refreshing,
                    state = state,
                    onRefresh = { runImport(showResult = true) },
                ),
        ) {
            val isLandscape = maxWidth > maxHeight && maxWidth >= 600.dp
            val detailsPaneWidth = (maxWidth * 0.36f).coerceIn(280.dp, 380.dp)

            Column(modifier = Modifier.fillMaxSize()) {
                LibraryTopBar(
                    query = gameSearchQuery,
                    onQueryChange = gamesListViewModel::setFilterText,
                    busy = refreshing || importingPackage,
                    onImport = { runImport(showResult = true) },
                    goToSettings = goToSettings,
                    goToControllerSettings = goToControllerSettings,
                    goToTitleManager = goToTitleManager,
                    goToGraphicPacks = goToGraphicPacks,
                    goToAboutAndWellU = goToAboutAndWellU,
                    openAndWellUFolder = {
                        if (!tryOpenAndWellUFolder(context)) {
                            snackbarHostState.showMessage(
                                coroutineScope,
                                tr("Failed to open AndWellU folder")
                            )
                        }
                    },
                    shareLogFile = {
                        when {
                            !logFileExists() -> snackbarHostState.showMessage(
                                coroutineScope,
                                tr("Log file doesn't exist")
                            )

                            !tryShareLogFile(context) -> snackbarHostState.showMessage(
                                coroutineScope,
                                tr("Failed to open log file")
                            )
                        }
                    },
                    compact = isLandscape,
                )

                when {
                    games.isEmpty() && gameSearchQuery.isBlank() -> {
                        EmptyLibraryState(
                            busy = refreshing || importingPackage,
                            onImport = { runImport(showResult = true) },
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth(),
                        )
                    }

                    games.isEmpty() -> {
                        MessageState(
                            iconRes = R.drawable.ic_search,
                            title = tr("No matching games"),
                            actionLabel = tr("Clear search"),
                            onAction = { gamesListViewModel.setFilterText("") },
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth(),
                        )
                    }

                    isLandscape -> {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .weight(1f)
                                .padding(start = 20.dp, end = 20.dp, top = 2.dp, bottom = 16.dp),
                            horizontalArrangement = Arrangement.spacedBy(16.dp),
                        ) {
                            if (heroGame != null) {
                                GameHeroCard(
                                    game = heroGame,
                                    actions = actions,
                                    vertical = true,
                                    modifier = Modifier
                                        .width(detailsPaneWidth)
                                        .fillMaxHeight(),
                                )
                            }
                            Column(
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight(),
                            ) {
                                LibraryFilterRow(
                                    filter = libraryFilter,
                                    onFilterChange = { libraryFilter = it },
                                    count = visibleGames.size,
                                    style = gameListStyle,
                                    onStyleChange = gamesListViewModel::setGameListStyle,
                                    horizontalPadding = 0.dp,
                                )
                                if (visibleGames.isEmpty()) {
                                    MessageState(
                                        iconRes = emptyFilterIconRes(libraryFilter),
                                        title = emptyFilterTitle(libraryFilter),
                                        actionLabel = tr("Clear filter"),
                                        onAction = { libraryFilter = LibraryFilter.ALL },
                                        modifier = Modifier
                                            .weight(1f)
                                            .fillMaxWidth(),
                                    )
                                } else {
                                    GameLibraryView(
                                        games = visibleGames,
                                        style = gameListStyle,
                                        selectedTitleId = heroGame?.titleId,
                                        actions = actions,
                                        onSelect = { selectedTitleId = it },
                                        contentPadding = PaddingValues(top = 8.dp, bottom = 24.dp),
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .weight(1f),
                                    )
                                }
                            }
                        }
                    }

                    else -> {
                        if (heroGame != null) {
                            GameHeroCard(
                                game = heroGame,
                                actions = actions,
                                modifier = Modifier.padding(horizontal = 20.dp, vertical = 4.dp),
                            )
                        }
                        Spacer(Modifier.height(10.dp))
                        LibraryFilterRow(
                            filter = libraryFilter,
                            onFilterChange = { libraryFilter = it },
                            count = visibleGames.size,
                            style = gameListStyle,
                            onStyleChange = gamesListViewModel::setGameListStyle,
                        )

                        if (visibleGames.isEmpty()) {
                            MessageState(
                                iconRes = emptyFilterIconRes(libraryFilter),
                                title = emptyFilterTitle(libraryFilter),
                                actionLabel = tr("Clear filter"),
                                onAction = { libraryFilter = LibraryFilter.ALL },
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxWidth(),
                            )
                        } else {
                            GameLibraryView(
                                games = visibleGames,
                                style = gameListStyle,
                                selectedTitleId = heroGame?.titleId,
                                actions = actions,
                                onSelect = { selectedTitleId = it },
                                contentPadding = PaddingValues(
                                    start = 20.dp,
                                    end = 20.dp,
                                    top = 12.dp,
                                    bottom = 28.dp,
                                ),
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .weight(1f),
                            )
                        }
                    }
                }
            }

            PullToRefreshDefaults.Indicator(
                modifier = Modifier.align(Alignment.TopCenter),
                isRefreshing = refreshing,
                state = state,
                containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                color = MaterialTheme.colorScheme.primary,
            )
        }
    }
}

@Composable
private fun GameLibraryView(
    games: List<Game>,
    style: GameListStyle,
    selectedTitleId: Long?,
    actions: GameActions,
    onSelect: (Long) -> Unit,
    contentPadding: PaddingValues,
    modifier: Modifier = Modifier,
) {
    when (style) {
        GameListStyle.LARGE -> LazyVerticalGrid(
            modifier = modifier,
            columns = GridCells.Adaptive(144.dp),
            contentPadding = contentPadding,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
            verticalArrangement = Arrangement.spacedBy(16.dp),
        ) {
            items(items = games, key = { it.titleId }) { game ->
                GameCard(
                    modifier = Modifier.animateItem(),
                    game = game,
                    selected = game.titleId == selectedTitleId,
                    actions = actions,
                    onSelect = { onSelect(game.titleId) },
                )
            }
        }

        GameListStyle.SMALL -> LazyVerticalGrid(
            modifier = modifier,
            columns = GridCells.Adaptive(92.dp),
            contentPadding = contentPadding,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            items(items = games, key = { it.titleId }) { game ->
                GameCard(
                    modifier = Modifier.animateItem(),
                    game = game,
                    selected = game.titleId == selectedTitleId,
                    actions = actions,
                    onSelect = { onSelect(game.titleId) },
                    compact = true,
                )
            }
        }

        GameListStyle.LIST -> LazyColumn(
            modifier = modifier,
            contentPadding = contentPadding,
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            lazyColumnItems(items = games, key = { it.titleId }) { game ->
                GameListRow(
                    modifier = Modifier.animateItem(),
                    game = game,
                    selected = game.titleId == selectedTitleId,
                    actions = actions,
                    onSelect = { onSelect(game.titleId) },
                )
            }
        }
    }
}

private fun emptyFilterTitle(filter: LibraryFilter): String = when (filter) {
    LibraryFilter.FAVORITES -> tr("No favorites yet")
    LibraryFilter.RECENT -> tr("No play history")
    LibraryFilter.ALL -> tr("No games yet")
}

private fun emptyFilterIconRes(filter: LibraryFilter): Int = when (filter) {
    LibraryFilter.FAVORITES -> R.drawable.ic_favorite
    LibraryFilter.RECENT -> R.drawable.ic_date_range
    LibraryFilter.ALL -> R.drawable.ic_controller
}

private enum class LibraryFilter {
    ALL,
    FAVORITES,
    RECENT,
}

private data class GameActions(
    val startGame: (Game) -> Unit,
    val setFavorite: (Game, Boolean) -> Unit,
    val editGameProfile: (Game) -> Unit,
    val removeShaderCaches: (Game) -> Unit,
    val aboutTitle: (Game) -> Unit,
    val createShortcut: (Game) -> Unit,
    val importUpdate: (Game) -> Unit,
    val importResourcePack: (Game) -> Unit,
)

@Composable
private fun LibraryTopBar(
    query: String,
    onQueryChange: (String) -> Unit,
    busy: Boolean,
    onImport: () -> Unit,
    goToSettings: () -> Unit,
    goToControllerSettings: () -> Unit,
    goToTitleManager: () -> Unit,
    goToGraphicPacks: () -> Unit,
    goToAboutAndWellU: () -> Unit,
    openAndWellUFolder: () -> Unit,
    shareLogFile: () -> Unit,
    compact: Boolean = false,
) {
    var searchExpanded by rememberSaveable { mutableStateOf(false) }
    val searchVisible = searchExpanded || query.isNotEmpty()
    val focusRequester = remember { FocusRequester() }
    val focusManager = LocalFocusManager.current

    BackHandler(enabled = searchVisible) {
        if (query.isNotEmpty()) {
            onQueryChange("")
        } else {
            searchExpanded = false
            focusManager.clearFocus()
        }
    }

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(
                start = 20.dp,
                end = 12.dp,
                top = if (compact) 4.dp else 10.dp,
                bottom = if (compact) 2.dp else 6.dp,
            ),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = "ANDWELLU",
                    fontSize = if (compact) 9.sp else 10.sp,
                    letterSpacing = 2.2.sp,
                    fontWeight = FontWeight.ExtraBold,
                    color = MaterialTheme.colorScheme.primary,
                )
                Text(
                    text = tr("Game library"),
                    fontSize = if (compact) 23.sp else 27.sp,
                    lineHeight = if (compact) 27.sp else 31.sp,
                    fontWeight = FontWeight.ExtraBold,
                    color = MaterialTheme.colorScheme.onBackground,
                )
            }
            RoundIconButton(
                onClick = {
                    if (searchVisible) {
                        onQueryChange("")
                        searchExpanded = false
                        focusManager.clearFocus()
                    } else {
                        searchExpanded = true
                    }
                },
                iconRes = R.drawable.ic_search,
                contentDescription = tr("Search games"),
            )
            Spacer(Modifier.width(8.dp))
            Button(
                onClick = onImport,
                enabled = !busy,
                shape = RoundedCornerShape(50),
                contentPadding = PaddingValues(horizontal = 14.dp),
                modifier = Modifier.height(40.dp),
            ) {
                if (busy) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(16.dp),
                        strokeWidth = 2.dp,
                        color = MaterialTheme.colorScheme.onPrimary,
                    )
                } else {
                    Icon(
                        painter = painterResource(R.drawable.ic_download),
                        contentDescription = null,
                        modifier = Modifier.size(17.dp),
                    )
                }
                Spacer(Modifier.width(6.dp))
                Text(
                    text = tr("Import"),
                    fontSize = 13.sp,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            Spacer(Modifier.width(2.dp))
            GameListToolBarActionsMenu(
                goToSettings = goToSettings,
                goToControllerSettings = goToControllerSettings,
                importGames = onImport,
                goToTitleManager = goToTitleManager,
                goToGraphicPacks = goToGraphicPacks,
                goToAboutAndWellU = goToAboutAndWellU,
                openAndWellUFolder = openAndWellUFolder,
                shareLogFile = shareLogFile,
            )
        }

        AnimatedVisibility(visible = searchVisible) {
            Column {
                Spacer(Modifier.height(10.dp))
                FrontendSearchField(
                    query = query,
                    hint = tr("Search games"),
                    onValueChange = onQueryChange,
                    focusRequester = focusRequester,
                    modifier = Modifier.padding(end = 8.dp),
                )
            }
        }
    }

    LaunchedEffect(searchVisible) {
        if (searchVisible) {
            delay(100)
            focusRequester.requestFocus()
        }
    }
}

@Composable
private fun RoundIconButton(
    onClick: () -> Unit,
    iconRes: Int,
    contentDescription: String?,
    modifier: Modifier = Modifier,
) {
    Box(
        modifier = modifier
            .size(42.dp)
            .clip(CircleShape)
            .background(MaterialTheme.colorScheme.surfaceContainerHigh)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Icon(
            painter = painterResource(iconRes),
            contentDescription = contentDescription,
            modifier = Modifier.size(20.dp),
            tint = MaterialTheme.colorScheme.onSurface,
        )
    }
}

@Composable
private fun FrontendSearchField(
    query: String,
    hint: String,
    onValueChange: (String) -> Unit,
    focusRequester: FocusRequester,
    modifier: Modifier = Modifier,
) {
    BasicTextField(
        value = query,
        onValueChange = onValueChange,
        singleLine = true,
        keyboardOptions = KeyboardOptions(
            platformImeOptions = PlatformImeOptions("flagNoFullscreen|flagNoExtractUi")
        ),
        textStyle = TextStyle(
            color = MaterialTheme.colorScheme.onSurface,
            fontSize = 15.sp,
        ),
        cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
        modifier = modifier
            .fillMaxWidth()
            .focusRequester(focusRequester),
        decorationBox = { innerTextField ->
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(46.dp)
                    .clip(RoundedCornerShape(16.dp))
                    .background(MaterialTheme.colorScheme.surfaceContainerHigh)
                    .padding(start = 14.dp, end = 8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_search),
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(19.dp),
                )
                Spacer(Modifier.width(10.dp))
                Box(
                    modifier = Modifier.weight(1f),
                    contentAlignment = Alignment.CenterStart,
                ) {
                    if (query.isEmpty()) {
                        Text(
                            text = hint,
                            fontSize = 15.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    innerTextField()
                }
                if (query.isNotEmpty()) {
                    Box(
                        modifier = Modifier
                            .size(30.dp)
                            .clip(CircleShape)
                            .clickable { onValueChange("") },
                        contentAlignment = Alignment.Center,
                    ) {
                        Icon(
                            painter = painterResource(R.drawable.ic_close_small),
                            contentDescription = tr("Clear search"),
                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }
        },
    )
}

@Composable
private fun GameHeroCard(
    game: Game,
    actions: GameActions,
    modifier: Modifier = Modifier,
    vertical: Boolean = false,
) {
    val darkTheme = isSystemInDarkTheme()
    val accent = heroAccentColor(game)
    val baseColor = MaterialTheme.colorScheme.surfaceContainerHigh
    val shape = RoundedCornerShape(26.dp)
    var menuExpanded by rememberSaveable(game.titleId) { mutableStateOf(false) }
    val icon = game.icon
    val playedText = playedTimeLabel(game)

    Box(
        modifier = modifier
            .then(
                if (vertical) Modifier
                else Modifier
                    .fillMaxWidth()
                    .height(200.dp)
            )
            .clip(shape)
            .background(baseColor),
    ) {
        if (icon != null) {
            Image(
                bitmap = icon,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .offset(
                        x = if (vertical) 22.dp else 34.dp,
                        y = if (vertical) (-18).dp else (-24).dp,
                    )
                    .size(if (vertical) 148.dp else 176.dp)
                    .graphicsLayer {
                        alpha = if (darkTheme) 0.30f else 0.22f
                        rotationZ = 7f
                    }
                    .clip(RoundedCornerShape(34.dp)),
            )
        }
        Box(
            modifier = Modifier
                .matchParentSize()
                .background(
                    Brush.horizontalGradient(
                        colorStops = arrayOf(
                            0f to baseColor,
                            0.58f to baseColor.copy(alpha = 0.92f),
                            1f to baseColor.copy(alpha = 0.48f),
                        )
                    )
                ),
        )
        Box(
            modifier = Modifier
                .matchParentSize()
                .background(
                    Brush.radialGradient(
                        colors = listOf(
                            accent.copy(alpha = if (darkTheme) 0.42f else 0.24f),
                            Color.Transparent,
                        ),
                        center = Offset(30f, 20f),
                        radius = 620f,
                    )
                ),
        )
        Box(
            modifier = Modifier
                .matchParentSize()
                .border(
                    width = 1.dp,
                    color = MaterialTheme.colorScheme.outline.copy(alpha = 0.26f),
                    shape = shape,
                ),
        )

        if (vertical) {
            BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
                val compact = maxHeight < 300.dp
                val contentPadding = if (compact) 12.dp else 16.dp
                val actionHeight = if (compact) 36.dp else 40.dp
                val actionFontSize = if (compact) 13.sp else 14.sp

                Column(
                    modifier = Modifier
                        .fillMaxSize()
                        .padding(contentPadding),
                ) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        if (game.isFavorite) {
                            FavoriteBadge()
                        }
                        Spacer(Modifier.weight(1f))
                        playedText?.let { text ->
                            Text(
                                text = text,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.Medium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                    Spacer(Modifier.height(if (compact) 8.dp else 12.dp))
                    GameCoverArt(
                        game = game,
                        modifier = Modifier.size(if (compact) 64.dp else 88.dp),
                        cornerRadius = if (compact) 18.dp else 22.dp,
                        borderColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.18f),
                    )
                    Spacer(Modifier.height(if (compact) 8.dp else 12.dp))
                    Text(
                        text = gameDisplayName(game),
                        fontSize = if (compact) 18.sp else 22.sp,
                        lineHeight = if (compact) 22.sp else 26.sp,
                        fontWeight = FontWeight.ExtraBold,
                        color = MaterialTheme.colorScheme.onSurface,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Spacer(Modifier.height(if (compact) 6.dp else 8.dp))
                    GameMetaChips(game)
                    Spacer(Modifier.weight(1f))
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(if (compact) 8.dp else 10.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Button(
                            onClick = { actions.startGame(game) },
                            shape = RoundedCornerShape(50),
                            contentPadding = PaddingValues(horizontal = 8.dp),
                            modifier = Modifier
                                .weight(1f)
                                .height(actionHeight),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_play_arrow),
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(4.dp))
                            Text(
                                text = tr("Play"),
                                fontSize = actionFontSize,
                                fontWeight = FontWeight.SemiBold,
                                maxLines = 1,
                            )
                        }
                        Box(modifier = Modifier.weight(1f)) {
                            FilledTonalButton(
                                onClick = { menuExpanded = true },
                                shape = RoundedCornerShape(50),
                                contentPadding = PaddingValues(horizontal = 8.dp),
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(actionHeight),
                            ) {
                                Icon(
                                    painter = painterResource(R.drawable.ic_tune),
                                    contentDescription = null,
                                    modifier = Modifier.size(18.dp),
                                )
                                Spacer(Modifier.width(4.dp))
                                Text(
                                    text = tr("Manage"),
                                    fontSize = actionFontSize,
                                    fontWeight = FontWeight.SemiBold,
                                    maxLines = 1,
                                )
                            }
                            GameContextMenu(
                                expanded = menuExpanded,
                                onDismissRequest = { menuExpanded = false },
                                game = game,
                                actions = actions,
                            )
                        }
                    }
                }
            }
        } else {
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(16.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    if (game.isFavorite) {
                        FavoriteBadge()
                    }
                    Spacer(Modifier.weight(1f))
                    playedText?.let { text ->
                        Text(
                            text = text,
                            fontSize = 11.sp,
                            fontWeight = FontWeight.Medium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
                Spacer(Modifier.weight(1f))
                Row(verticalAlignment = Alignment.Bottom) {
                    GameCoverArt(
                        game = game,
                        modifier = Modifier.size(78.dp),
                        cornerRadius = 20.dp,
                        borderColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.18f),
                    )
                    Spacer(Modifier.width(14.dp))
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = gameDisplayName(game),
                            fontSize = 20.sp,
                            lineHeight = 24.sp,
                            fontWeight = FontWeight.ExtraBold,
                            color = MaterialTheme.colorScheme.onSurface,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Spacer(Modifier.height(7.dp))
                        GameMetaChips(game)
                    }
                }
                Spacer(Modifier.height(12.dp))
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Button(
                        onClick = { actions.startGame(game) },
                        shape = RoundedCornerShape(50),
                        contentPadding = PaddingValues(horizontal = 20.dp),
                        modifier = Modifier.height(40.dp),
                    ) {
                        Icon(
                            painter = painterResource(R.drawable.ic_play_arrow),
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = tr("Play"),
                            fontSize = 14.sp,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                    Spacer(Modifier.width(10.dp))
                    Box {
                        FilledTonalButton(
                            onClick = { menuExpanded = true },
                            shape = RoundedCornerShape(50),
                            contentPadding = PaddingValues(horizontal = 16.dp),
                            modifier = Modifier.height(40.dp),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_tune),
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.width(4.dp))
                            Text(
                                text = tr("Manage"),
                                fontSize = 14.sp,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                        GameContextMenu(
                            expanded = menuExpanded,
                            onDismissRequest = { menuExpanded = false },
                            game = game,
                            actions = actions,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun GameMetaChips(game: Game) {
    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        MetaChip(regionToString(game.region))
        if (game.version.toInt() > 0) {
            MetaChip("v${game.version}")
        }
        if (game.dlc.toInt() > 0) {
            MetaChip("DLC ${game.dlc}")
        }
    }
}

@Composable
private fun FavoriteBadge() {
    val tint = if (isSystemInDarkTheme()) Color(0xFFFFD166) else Color(0xFF9A6500)
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(50))
            .background(MaterialTheme.colorScheme.surface.copy(alpha = 0.72f))
            .padding(horizontal = 8.dp, vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(
            painter = painterResource(R.drawable.ic_favorite),
            contentDescription = null,
            modifier = Modifier.size(13.dp),
            tint = tint,
        )
        Spacer(Modifier.width(4.dp))
        Text(
            text = tr("Favorite"),
            fontSize = 11.sp,
            fontWeight = FontWeight.SemiBold,
            color = tint,
        )
    }
}

@Composable
private fun MetaChip(text: String) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(8.dp))
            .background(MaterialTheme.colorScheme.surface.copy(alpha = 0.72f))
            .padding(horizontal = 8.dp, vertical = 4.dp),
    ) {
        Text(
            text = text,
            fontSize = 11.sp,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
    }
}

@Composable
private fun LibraryFilterRow(
    filter: LibraryFilter,
    onFilterChange: (LibraryFilter) -> Unit,
    count: Int,
    style: GameListStyle,
    onStyleChange: (GameListStyle) -> Unit,
    modifier: Modifier = Modifier,
    horizontalPadding: Dp = 20.dp,
) {
    Row(
        modifier = modifier
            .fillMaxWidth()
            .padding(horizontal = horizontalPadding, vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Row(
            modifier = Modifier
                .weight(1f)
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            FilterPill(tr("All"), filter == LibraryFilter.ALL) {
                onFilterChange(LibraryFilter.ALL)
            }
            FilterPill(tr("Favorites"), filter == LibraryFilter.FAVORITES) {
                onFilterChange(LibraryFilter.FAVORITES)
            }
            FilterPill(tr("Recent"), filter == LibraryFilter.RECENT) {
                onFilterChange(LibraryFilter.RECENT)
            }
        }
        Spacer(Modifier.width(8.dp))
        Text(
            text = tr("Games: {0}", count),
            fontSize = 12.sp,
            fontWeight = FontWeight.Medium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
        Spacer(Modifier.width(8.dp))
        GameListStyleToggle(
            style = style,
            onStyleChange = onStyleChange,
        )
    }
}

private val GameListStyle.iconRes: Int
    get() = when (this) {
        GameListStyle.LARGE -> R.drawable.ic_grid_large
        GameListStyle.SMALL -> R.drawable.ic_grid_small
        GameListStyle.LIST -> R.drawable.ic_lists
    }

private fun GameListStyle.label(): String = when (this) {
    GameListStyle.LARGE -> tr("Large icons")
    GameListStyle.SMALL -> tr("Small icons")
    GameListStyle.LIST -> tr("List")
}

@Composable
private fun GameListStyleToggle(
    style: GameListStyle,
    onStyleChange: (GameListStyle) -> Unit,
) {
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(50))
            .background(MaterialTheme.colorScheme.surfaceContainerHigh)
            .padding(2.dp),
        horizontalArrangement = Arrangement.spacedBy(2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        GameListStyle.entries.forEach { entry ->
            val selected = entry == style
            Box(
                modifier = Modifier
                    .size(width = 30.dp, height = 28.dp)
                    .clip(RoundedCornerShape(50))
                    .background(
                        if (selected) MaterialTheme.colorScheme.primary
                        else Color.Transparent
                    )
                    .clickable { onStyleChange(entry) },
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    painter = painterResource(entry.iconRes),
                    contentDescription = entry.label(),
                    modifier = Modifier.size(16.dp),
                    tint = if (selected) MaterialTheme.colorScheme.onPrimary
                    else MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun FilterPill(
    label: String,
    selected: Boolean,
    onClick: () -> Unit,
) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(50))
            .background(
                if (selected) MaterialTheme.colorScheme.primary
                else MaterialTheme.colorScheme.surfaceContainerHigh
            )
            .clickable(onClick = onClick)
            .padding(horizontal = 13.dp, vertical = 7.dp),
    ) {
        Text(
            text = label,
            fontSize = 12.sp,
            fontWeight = FontWeight.SemiBold,
            color = if (selected) MaterialTheme.colorScheme.onPrimary
            else MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
    }
}

@Composable
private fun GameCard(
    game: Game,
    selected: Boolean,
    actions: GameActions,
    onSelect: () -> Unit,
    modifier: Modifier = Modifier,
    compact: Boolean = false,
) {
    var contextMenuExpanded by rememberSaveable { mutableStateOf(false) }
    val shape = RoundedCornerShape(if (compact) 14.dp else 20.dp)

    Column(
        modifier = modifier
            .clip(RoundedCornerShape(if (compact) 16.dp else 22.dp))
            .combinedClickable(
                onClick = {
                    onSelect()
                    actions.startGame(game)
                },
                onLongClick = { contextMenuExpanded = true },
            )
            .padding(bottom = if (compact) 4.dp else 6.dp),
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .aspectRatio(1f)
                .clip(shape),
        ) {
            GameCoverArt(
                game = game,
                modifier = Modifier.fillMaxSize(),
                cornerRadius = if (compact) 14.dp else 20.dp,
            )
            Box(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .fillMaxWidth()
                    .height(if (compact) 36.dp else 72.dp)
                    .background(
                        Brush.verticalGradient(
                            listOf(Color.Transparent, Color.Black.copy(alpha = 0.64f))
                        )
                    ),
            )
            Box(
                modifier = Modifier
                    .matchParentSize()
                    .border(
                        width = if (selected) (if (compact) 2.dp else 2.5.dp) else 1.dp,
                        color = if (selected) MaterialTheme.colorScheme.primary
                        else MaterialTheme.colorScheme.outline.copy(alpha = 0.22f),
                        shape = shape,
                    ),
            )
            if (game.isFavorite) {
                Box(
                    modifier = Modifier
                        .align(Alignment.TopStart)
                        .padding(if (compact) 5.dp else 8.dp)
                        .size(if (compact) 20.dp else 28.dp)
                        .clip(CircleShape)
                        .background(Color.Black.copy(alpha = 0.56f)),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_favorite),
                        contentDescription = null,
                        modifier = Modifier.size(if (compact) 11.dp else 15.dp),
                        tint = Color(0xFFFFD166),
                    )
                }
            }
            Box(
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(if (compact) 4.dp else 6.dp)
                    .size(if (compact) 26.dp else 36.dp)
                    .clip(CircleShape)
                    .background(Color.Black.copy(alpha = 0.48f))
                    .clickable { contextMenuExpanded = true },
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_more_vert),
                    contentDescription = tr("More options"),
                    modifier = Modifier.size(if (compact) 13.dp else 18.dp),
                    tint = Color.White,
                )
            }
            if (!compact) {
                Row(
                    modifier = Modifier
                        .align(Alignment.BottomStart)
                        .padding(9.dp),
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    if (game.version.toInt() > 0) {
                        CoverBadge("v${game.version}")
                    }
                    if (game.dlc.toInt() > 0) {
                        CoverBadge("DLC ${game.dlc}")
                    }
                }
            }
            if (selected) {
                Box(
                    modifier = Modifier
                        .align(Alignment.BottomEnd)
                        .padding(if (compact) 5.dp else 8.dp)
                        .size(if (compact) 18.dp else 24.dp)
                        .clip(CircleShape)
                        .background(MaterialTheme.colorScheme.primary),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_check),
                        contentDescription = null,
                        modifier = Modifier.size(if (compact) 11.dp else 15.dp),
                        tint = MaterialTheme.colorScheme.onPrimary,
                    )
                }
            }
            GameContextMenu(
                expanded = contextMenuExpanded,
                onDismissRequest = { contextMenuExpanded = false },
                game = game,
                actions = actions,
            )
        }
        Spacer(Modifier.height(if (compact) 5.dp else 8.dp))
        Text(
            text = gameDisplayName(game),
            modifier = Modifier.padding(horizontal = 2.dp),
            fontSize = if (compact) 12.sp else 14.sp,
            lineHeight = if (compact) 15.sp else 18.sp,
            fontWeight = FontWeight.SemiBold,
            color = if (selected) MaterialTheme.colorScheme.primary
            else MaterialTheme.colorScheme.onSurface,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        if (!compact) {
            Spacer(Modifier.height(2.dp))
            Text(
                text = regionToString(game.region),
                modifier = Modifier.padding(horizontal = 2.dp),
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

@Composable
private fun GameListRow(
    game: Game,
    selected: Boolean,
    actions: GameActions,
    onSelect: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var contextMenuExpanded by rememberSaveable { mutableStateOf(false) }
    val shape = RoundedCornerShape(16.dp)
    val meta = buildList {
        add(regionToString(game.region))
        if (game.version.toInt() > 0) add("v${game.version}")
        if (game.dlc.toInt() > 0) add("DLC ${game.dlc}")
    }.joinToString(" · ")

    Box(modifier = modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clip(shape)
                .background(
                    if (selected) MaterialTheme.colorScheme.primary.copy(alpha = 0.12f)
                    else MaterialTheme.colorScheme.surfaceContainerHigh
                )
                .border(
                    width = if (selected) 1.5.dp else 1.dp,
                    color = if (selected) MaterialTheme.colorScheme.primary
                    else MaterialTheme.colorScheme.outline.copy(alpha = 0.18f),
                    shape = shape,
                )
                .combinedClickable(
                    onClick = {
                        onSelect()
                        actions.startGame(game)
                    },
                    onLongClick = { contextMenuExpanded = true },
                )
                .padding(horizontal = 10.dp, vertical = 9.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            GameCoverArt(
                game = game,
                modifier = Modifier.size(58.dp),
                cornerRadius = 12.dp,
            )
            Spacer(Modifier.width(12.dp))
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = gameDisplayName(game),
                    fontSize = 15.sp,
                    lineHeight = 19.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = if (selected) MaterialTheme.colorScheme.primary
                    else MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Spacer(Modifier.height(3.dp))
                Text(
                    text = meta,
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            if (game.isFavorite) {
                Icon(
                    painter = painterResource(R.drawable.ic_favorite),
                    contentDescription = null,
                    modifier = Modifier
                        .padding(start = 6.dp)
                        .size(16.dp),
                    tint = Color(0xFFF0B429),
                )
            }
            Box(
                modifier = Modifier
                    .padding(start = 4.dp)
                    .size(36.dp)
                    .clip(CircleShape)
                    .clickable { contextMenuExpanded = true },
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_more_vert),
                    contentDescription = tr("More options"),
                    modifier = Modifier.size(18.dp),
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        GameContextMenu(
            expanded = contextMenuExpanded,
            onDismissRequest = { contextMenuExpanded = false },
            game = game,
            actions = actions,
        )
    }
}

@Composable
private fun CoverBadge(text: String) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(6.dp))
            .background(Color.Black.copy(alpha = 0.62f))
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = text,
            color = Color.White,
            fontSize = 10.sp,
            fontWeight = FontWeight.Bold,
            maxLines = 1,
        )
    }
}

@Composable
private fun GameCoverArt(
    game: Game,
    modifier: Modifier = Modifier,
    cornerRadius: Dp = 20.dp,
    borderColor: Color? = null,
) {
    val shape = RoundedCornerShape(cornerRadius)
    val icon = game.icon
    Box(
        modifier = modifier
            .clip(shape)
            .background(MaterialTheme.colorScheme.surfaceVariant),
        contentAlignment = Alignment.Center,
    ) {
        if (icon != null) {
            Image(
                bitmap = icon,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
        } else {
            Icon(
                painter = painterResource(R.drawable.ic_question_mark),
                contentDescription = null,
                modifier = Modifier.fillMaxSize(0.42f),
                tint = MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.7f),
            )
        }
        if (borderColor != null) {
            Box(
                modifier = Modifier
                    .matchParentSize()
                    .border(1.dp, borderColor, shape),
            )
        }
    }
}

@Composable
private fun EmptyLibraryState(
    busy: Boolean,
    onImport: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Box(
        modifier = modifier.padding(horizontal = 20.dp, vertical = 16.dp),
        contentAlignment = Alignment.Center,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(28.dp))
                .background(MaterialTheme.colorScheme.surfaceContainerHigh)
                .padding(28.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Box(
                modifier = Modifier
                    .size(72.dp)
                    .clip(CircleShape)
                    .background(MaterialTheme.colorScheme.primary.copy(alpha = 0.14f)),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_controller),
                    contentDescription = null,
                    modifier = Modifier.size(36.dp),
                    tint = MaterialTheme.colorScheme.primary,
                )
            }
            Spacer(Modifier.height(18.dp))
            Text(
                text = tr("No games yet"),
                fontSize = 21.sp,
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            Spacer(Modifier.height(8.dp))
            Text(
                text = tr("No games yet description"),
                fontSize = 13.sp,
                lineHeight = 20.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
            )
            Spacer(Modifier.height(20.dp))
            Button(
                onClick = onImport,
                enabled = !busy,
                shape = RoundedCornerShape(50),
                contentPadding = PaddingValues(horizontal = 20.dp),
                modifier = Modifier.height(44.dp),
            ) {
                if (busy) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(17.dp),
                        strokeWidth = 2.dp,
                        color = MaterialTheme.colorScheme.onPrimary,
                    )
                } else {
                    Icon(
                        painter = painterResource(R.drawable.ic_download),
                        contentDescription = null,
                        modifier = Modifier.size(18.dp),
                    )
                }
                Spacer(Modifier.width(7.dp))
                Text(
                    text = tr("One-click import"),
                    fontSize = 14.sp,
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }
    }
}

@Composable
private fun MessageState(
    iconRes: Int,
    title: String,
    actionLabel: String? = null,
    onAction: (() -> Unit)? = null,
    modifier: Modifier = Modifier,
) {
    Box(
        modifier = modifier.padding(horizontal = 20.dp, vertical = 12.dp),
        contentAlignment = Alignment.Center,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(24.dp))
                .background(MaterialTheme.colorScheme.surfaceContainerHigh)
                .padding(24.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Box(
                modifier = Modifier
                    .size(56.dp)
                    .clip(CircleShape)
                    .background(MaterialTheme.colorScheme.primary.copy(alpha = 0.14f)),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    painter = painterResource(iconRes),
                    contentDescription = null,
                    modifier = Modifier.size(28.dp),
                    tint = MaterialTheme.colorScheme.primary,
                )
            }
            Spacer(Modifier.height(14.dp))
            Text(
                text = title,
                fontSize = 18.sp,
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            if (actionLabel != null && onAction != null) {
                Spacer(Modifier.height(16.dp))
                FilledTonalButton(
                    onClick = onAction,
                    shape = RoundedCornerShape(50),
                ) {
                    MaterialButtonIconText(iconRes, actionLabel)
                }
            }
        }
    }
}

@Composable
private fun ShaderCachesConfirmationDialog(
    gameName: String,
    onDismissRequest: () -> Unit,
    onConfirm: () -> Unit,
) {
    AlertDialog(
        title = { Text(tr("Remove shader caches")) },
        text = { Text(tr("Remove the shader caches for {0}?", gameName)) },
        dismissButton = {
            TextButton(onClick = onDismissRequest) {
                Icon(
                    painter = painterResource(R.drawable.ic_close),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(tr("No"))
            }
        },
        onDismissRequest = onDismissRequest,
        confirmButton = {
            TextButton(onClick = onConfirm) {
                Icon(
                    painter = painterResource(R.drawable.ic_check),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(tr("Yes"))
            }
        },
    )
}

@Composable
private fun GameContextMenu(
    expanded: Boolean,
    onDismissRequest: () -> Unit,
    game: Game,
    actions: GameActions,
) {
    @Composable
    fun GameContextMenuItem(
        onClick: () -> Unit,
        text: String,
        iconRes: Int,
        enabled: Boolean = true,
        trailingIcon: @Composable (() -> Unit)? = null,
    ) {
        DropdownMenuItem(
            enabled = enabled,
            onClick = {
                onDismissRequest()
                onClick()
            },
            leadingIcon = {
                Icon(
                    painter = painterResource(iconRes),
                    contentDescription = null,
                )
            },
            text = {
                Text(text = text)
            },
            trailingIcon = trailingIcon,
        )
    }
    DropdownMenu(expanded = expanded, onDismissRequest = onDismissRequest) {
        val gameTitleHasCaches = remember(game.titleId, expanded) {
            expanded && NativeGameTitles.titleHasShaderCacheFiles(game.titleId)
        }
        GameContextMenuItem(
            onClick = { actions.importUpdate(game) },
            text = tr("Import update"),
            iconRes = R.drawable.ic_upgrade,
        )
        GameContextMenuItem(
            onClick = { actions.importResourcePack(game) },
            text = tr("Import resource pack"),
            iconRes = R.drawable.ic_package_2,
        )
        GameContextMenuItem(
            onClick = { actions.setFavorite(game, !game.isFavorite) },
            text = tr("Favorite"),
            iconRes = R.drawable.ic_favorite,
            trailingIcon = { Checkbox(checked = game.isFavorite, onCheckedChange = null) },
        )
        GameContextMenuItem(
            onClick = { actions.editGameProfile(game) },
            text = tr("Edit game profile"),
            iconRes = R.drawable.ic_tune,
        )
        GameContextMenuItem(
            enabled = gameTitleHasCaches,
            onClick = { actions.removeShaderCaches(game) },
            text = tr("Remove shader caches"),
            iconRes = R.drawable.ic_delete,
        )
        GameContextMenuItem(
            onClick = { actions.aboutTitle(game) },
            text = tr("About title"),
            iconRes = R.drawable.ic_info,
        )
        GameContextMenuItem(
            onClick = { actions.createShortcut(game) },
            text = tr("Create shortcut"),
            iconRes = R.drawable.ic_add,
        )
    }
}

@Composable
private fun GameListToolBarActionsMenu(
    openAndWellUFolder: () -> Unit,
    shareLogFile: () -> Unit,
    importGames: () -> Unit,
    goToSettings: () -> Unit,
    goToControllerSettings: () -> Unit,
    goToTitleManager: () -> Unit,
    goToGraphicPacks: () -> Unit,
    goToAboutAndWellU: () -> Unit,
) {
    var expandMenu by remember { mutableStateOf(false) }

    @Composable
    fun DropdownMenuItem(onClick: () -> Unit, text: String, iconRes: Int) {
        MaterialDropdownMenuItem(
            onClick = {
                onClick()
                expandMenu = false
            },
            leadingIcon = {
                Icon(
                    painter = painterResource(iconRes),
                    contentDescription = null,
                )
            },
            text = { Text(text) },
        )
    }
    Box {
        RoundIconButton(
            onClick = { expandMenu = true },
            iconRes = R.drawable.ic_more_vert,
            contentDescription = tr("More options"),
        )
        DropdownMenu(
            expanded = expandMenu,
            onDismissRequest = { expandMenu = false }
        ) {
            DropdownMenuItem(
                onClick = importGames,
                text = tr("Import games and patches"),
                iconRes = R.drawable.ic_download,
            )
            DropdownMenuItem(
                onClick = goToSettings,
                text = tr("Settings"),
                iconRes = R.drawable.ic_settings,
            )
            DropdownMenuItem(
                onClick = goToControllerSettings,
                text = tr("Controller settings"),
                iconRes = R.drawable.ic_controller,
            )
            DropdownMenuItem(
                onClick = goToGraphicPacks,
                text = tr("Graphic packs"),
                iconRes = R.drawable.ic_palette,
            )
            DropdownMenuItem(
                onClick = goToTitleManager,
                text = tr("Title manager"),
                iconRes = R.drawable.ic_box,
            )
            DropdownMenuItem(
                onClick = openAndWellUFolder,
                text = tr("Open AndWellU folder"),
                iconRes = R.drawable.ic_folder_open,
            )
            DropdownMenuItem(
                onClick = shareLogFile,
                text = tr("Share log file"),
                iconRes = R.drawable.ic_share,
            )
            DropdownMenuItem(
                onClick = goToAboutAndWellU,
                text = tr("About AndWellU"),
                iconRes = R.drawable.ic_info,
            )
        }
    }
}

@Composable
private fun ImportPackageDialog(
    gameName: String,
    kind: PackageKind,
    onDismiss: () -> Unit,
    onPickFolder: () -> Unit,
    onPickZip: () -> Unit,
) {
    val title = when (kind) {
        PackageKind.UPDATE -> tr("Import update - {0}", gameName)
        PackageKind.RESOURCE -> tr("Import resource pack - {0}", gameName)
    }
    val description = when (kind) {
        PackageKind.UPDATE -> tr(
            "Choose an extracted update package folder or a ZIP archive. " +
                "It will be installed into the current game folder and the list will refresh."
        )

        PackageKind.RESOURCE -> tr(
            "Choose an extracted resource pack folder (containing content/ or rules.txt) " +
                "or a ZIP archive. Rules will be generated and the pack will be enabled automatically."
        )
    }
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title) },
        text = {
            Column {
                Text(description)
                TextButton(
                    modifier = Modifier.fillMaxWidth(),
                    onClick = onPickFolder,
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_folder_open),
                        contentDescription = null,
                        modifier = Modifier.size(18.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(tr("Choose folder"))
                }
                TextButton(
                    modifier = Modifier.fillMaxWidth(),
                    onClick = onPickZip,
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_folder_zip),
                        contentDescription = null,
                        modifier = Modifier.size(18.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(tr("Choose ZIP archive"))
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Icon(
                    painter = painterResource(R.drawable.ic_close),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(tr("Cancel"))
            }
        },
    )
}

private fun gameDisplayName(game: Game): String {
    return game.name?.takeIf { it.isNotBlank() } ?: "%016X".format(game.titleId)
}

private fun heroAccentColor(game: Game): Color {
    val accents = listOf(
        Color(0xFF4F8DFF),
        Color(0xFFFF8A4C),
        Color(0xFF37C4A3),
        Color(0xFFB67CFF),
        Color(0xFFFFC247),
        Color(0xFFFF6B8B),
    )
    return accents[(game.titleId % accents.size).toInt()]
}

private fun lastPlayedKey(game: Game): Int {
    val year = game.lastPlayedYear.toInt()
    val month = game.lastPlayedMonth.toInt()
    val day = game.lastPlayedDay.toInt()
    if (year <= 0 || month <= 0 || day <= 0) {
        return 0
    }
    return year * 10000 + month * 100 + day
}

@Composable
private fun playedTimeLabel(game: Game): String? {
    val minutes = game.minutesPlayed
    return when {
        minutes <= 0 -> null
        minutes < 60 -> tr("Minutes: {0}", minutes)
        else -> tr("Hours: {0} Minutes: {1}", minutes / 60, minutes % 60)
    }
}

private fun packageImportResultMessage(
    result: PackageImportResult,
    kind: PackageKind,
): String {
    val names = result.importedNames.joinToString("、")
    return when (result.status) {
        PackageImportStatus.SUCCESS -> when (kind) {
            PackageKind.UPDATE -> tr("Update imported: {0}", names)
            PackageKind.RESOURCE -> tr("Resource pack imported: {0}", names)
        }

        PackageImportStatus.NO_STORAGE_PERMISSION -> tr("Grant file access permission first")
        PackageImportStatus.GAME_DIRECTORY_NOT_FOUND -> tr("Game folder not found")
        PackageImportStatus.INVALID_UPDATE_PACKAGE -> tr("Update package is not valid for this game")
        PackageImportStatus.NO_RESOURCE_PACK_FOUND -> tr("No importable resource pack found")
        PackageImportStatus.INVALID_SELECTION -> tr("Please choose the package folder, not the game folder")
        PackageImportStatus.FAILED -> tr("Import failed")
    }
}

private data class PackageImportRequest(
    val game: Game,
    val kind: PackageKind,
)

private enum class PackageImportSource {
    FOLDER,
    ZIP,
}

private const val LOG_FILE_NAME = "log.txt"

private fun logFileExists(): Boolean {
    return File(NativeActiveSettings.getUserDataPath()).resolve(LOG_FILE_NAME).isFile
}

private fun tryShareLogFile(context: Context): Boolean {
    try {
        val fileUri = DocumentsContract.buildDocumentUri(
            DocumentsProvider.AUTHORITY,
            DocumentsProvider.ROOT_ID + "/$LOG_FILE_NAME"
        )

        val documentFile = DocumentFile.fromSingleUri(context, fileUri)!!

        val intent = Intent(Intent.ACTION_SEND)
            .setDataAndType(documentFile.uri, "text/plain")
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            .putExtra(Intent.EXTRA_STREAM, documentFile.uri)

        context.startActivity(Intent.createChooser(intent, null))

        return true
    } catch (_: Exception) {
        return false
    }
}

private fun tryOpenAndWellUFolder(context: Context): Boolean {
    try {
        val folder = DefaultGamesDirectory.get(context)
        folder.mkdirs()
        val relativePath = "primary:Download/${folder.name}"
        val intent = Intent(Intent.ACTION_VIEW)
            .addCategory(Intent.CATEGORY_DEFAULT)
            .setDataAndType(
                DocumentsContract.buildDocumentUri(
                    "com.android.externalstorage.documents",
                    relativePath
                ),
                "vnd.android.document/directory"
            )
            .addFlags(
                Intent.FLAG_GRANT_READ_URI_PERMISSION
                        or Intent.FLAG_GRANT_WRITE_URI_PERMISSION
            )
        context.startActivity(intent)

        return true
    } catch (_: Exception) {
        return false
    }
}