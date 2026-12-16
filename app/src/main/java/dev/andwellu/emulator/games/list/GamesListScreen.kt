@file:OptIn(
    ExperimentalMaterial3Api::class, ExperimentalFoundationApi::class,
)

package dev.andwellu.emulator.games.list

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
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
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.style.TextOverflow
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
import dev.andwellu.emulator.common.ui.components.FilledSearchToolbar
import dev.andwellu.emulator.common.ui.extensions.showMessage
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.games.GameIcon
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
    goToTitleManager: () -> Unit,
    goToGraphicPacks: () -> Unit,
    goToAboutAndWellU: () -> Unit,
    tryCreateShortcut: (Game) -> Boolean,
) {
    val lifecycleOwner = LocalLifecycleOwner.current
    val lifecycleState by lifecycleOwner.lifecycle.currentStateFlow.collectAsState()
    val coroutineScope = rememberCoroutineScope()
    var refreshing by remember { mutableStateOf(false) }
    val snackbarHostState = remember { SnackbarHostState() }
    val gameSearchQuery by gamesListViewModel.filterText.collectAsStateWithLifecycle()
    val games by gamesListViewModel.games.collectAsStateWithLifecycle()
    val context = LocalContext.current

    var importDialogRequest by remember { mutableStateOf<PackageImportRequest?>(null) }
    var importingPackage by remember { mutableStateOf(false) }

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
            gameName = request.game.name ?: "%016X".format(request.game.titleId),
            kind = request.kind,
            onDismiss = { importDialogRequest = null },
            onPickFolder = { folderPickerLauncher.launch(null) },
            onPickZip = { zipPickerLauncher.launch(arrayOf("*/*")) },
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

    Scaffold(
        snackbarHost = { SnackbarHost(hostState = snackbarHostState) },
        topBar = {
            FilledSearchToolbar(
                actions = {
                    TextButton(
                        enabled = !refreshing,
                        onClick = { runImport(showResult = true) },
                    ) {
                        Text(
                            text = tr("One-click import"),
                            fontSize = 14.sp,
                        )
                    }
                    GameListToolBarActionsMenu(
                        goToSettings = goToSettings,
                        importGames = { runImport(showResult = true) },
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
                            if (!logFileExists()) {
                                snackbarHostState.showMessage(
                                    coroutineScope,
                                    tr("Log file doesn't exist")
                                )
                                return@GameListToolBarActionsMenu
                            }

                            if (!tryShareLogFile(context)) {
                                snackbarHostState.showMessage(
                                    coroutineScope,
                                    tr("Failed to open log file")
                                )
                            }
                        },
                    )
                },
                hint = tr("Search games"),
                query = gameSearchQuery,
                onValueChange = gamesListViewModel::setFilterText
            )
        },
    ) { scaffoldPadding ->
        Box(
            modifier = Modifier
                .padding(scaffoldPadding)
                .fillMaxSize()
                .pullToRefresh(
                    isRefreshing = refreshing,
                    state = state,
                    onRefresh = { runImport(showResult = true) },
                ),
        ) {
            GameList(
                games = games,
                setFavorite = gamesListViewModel::setGameTitleFavorite,
                deleteShaderCaches = {
                    gamesListViewModel.removeShadersForGame(it)
                    snackbarHostState.showMessage(coroutineScope, tr("Shader caches removed"))
                },
                startGame = startGame,
                goToGameDetails = goToGameDetails,
                goToGameEditProfile = goToGameEditProfile,
                createShortcut = {
                    if (!tryCreateShortcut(it)) {
                        snackbarHostState.showMessage(
                            coroutineScope,
                            tr("Couldn't create shortcut for game")
                        )
                    }
                },
                onImportUpdate = {
                    importDialogRequest = PackageImportRequest(it, PackageKind.UPDATE)
                },
                onImportResourcePack = {
                    importDialogRequest = PackageImportRequest(it, PackageKind.RESOURCE)
                },
            )

            PullToRefreshDefaults.Indicator(
                modifier = Modifier.align(Alignment.TopCenter),
                isRefreshing = refreshing,
                state = state,
                containerColor = MaterialTheme.colorScheme.surfaceVariant,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun GameList(
    games: List<Game>,
    startGame: (Game) -> Unit,
    goToGameDetails: (Game) -> Unit,
    goToGameEditProfile: (Game) -> Unit,
    setFavorite: (Game, Boolean) -> Unit,
    createShortcut: (Game) -> Unit,
    deleteShaderCaches: (Game) -> Unit,
    onImportUpdate: (Game) -> Unit,
    onImportResourcePack: (Game) -> Unit,
) {
    LazyVerticalGrid(
        modifier = Modifier
            .padding(8.dp)
            .fillMaxSize(),
        columns = GridCells.Adaptive(620.dp),
    ) {
        items(items = games, key = { it.path }) { game ->
            var showDeleteShaderConfirmationDialog by remember { mutableStateOf(false) }
            GameListItem(
                modifier = Modifier.animateItem(),
                game = game,
                onStartGame = startGame,
                onIsFavoriteChanged = { isFavorite ->
                    setFavorite(game, isFavorite)
                },
                onEditGameProfile = {
                    goToGameEditProfile(game)
                },
                onRemoveShaderCaches = { showDeleteShaderConfirmationDialog = true },
                onAboutTitle = {
                    goToGameDetails(game)
                },
                onCreateShortcut = {
                    createShortcut(game)
                },
                onImportUpdate = { onImportUpdate(game) },
                onImportResourcePack = { onImportResourcePack(game) },
            )

            if (showDeleteShaderConfirmationDialog) {
                ShaderCachesConfirmationDialog(
                    gameName = game.name ?: "",
                    onDismissRequest = { showDeleteShaderConfirmationDialog = false },
                    onConfirm = {
                        deleteShaderCaches(game)
                        showDeleteShaderConfirmationDialog = false
                    },
                )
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
        dismissButton = { TextButton(onClick = onDismissRequest) { Text(tr("No")) } },
        onDismissRequest = onDismissRequest,
        confirmButton = { TextButton(onClick = onConfirm) { Text(tr("Yes")) } },
    )
}

@Composable
private fun GameListItem(
    onStartGame: (Game) -> Unit,
    onIsFavoriteChanged: (Boolean) -> Unit,
    onEditGameProfile: () -> Unit,
    onRemoveShaderCaches: () -> Unit,
    onAboutTitle: () -> Unit,
    onCreateShortcut: () -> Unit,
    onImportUpdate: () -> Unit,
    onImportResourcePack: () -> Unit,
    game: Game,
    modifier: Modifier = Modifier,
) {
    var contextMenuExpanded by rememberSaveable { mutableStateOf(false) }
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = modifier
            .combinedClickable(
                onClick = { onStartGame(game) },
                onLongClick = {
                    contextMenuExpanded = true
                },
            )
            .padding(8.dp)
            .fillMaxWidth(),
    ) {
        Box {
            GameIcon(
                game = game,
                modifier = Modifier.size(60.dp),
            )
            if (game.isFavorite) {
                Icon(
                    modifier = Modifier
                        .align(Alignment.TopEnd)
                        .padding(2.dp)
                        .size(24.dp)
                        .clip(CircleShape)
                        .background(MaterialTheme.colorScheme.surfaceVariant),
                    painter = painterResource(R.drawable.ic_favorite),
                    tint = MaterialTheme.colorScheme.primary,
                    contentDescription = null
                )
            }
        }
        Text(
            modifier = Modifier
                .weight(1f)
                .padding(horizontal = 8.dp),
            text = game.name ?: "",
            fontSize = 24.sp,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        Box {
            IconButton(onClick = { contextMenuExpanded = true }) {
                Icon(
                    painter = painterResource(R.drawable.ic_more_vert),
                    contentDescription = tr("More options"),
                )
            }
            GameContextMenu(
                expanded = contextMenuExpanded,
                onDismissRequest = { contextMenuExpanded = false },
                game = game,
                onIsFavoriteChanged = onIsFavoriteChanged,
                onEditGameProfile = onEditGameProfile,
                onRemoveShaderCaches = onRemoveShaderCaches,
                onAboutTitle = onAboutTitle,
                onCreateShortcut = onCreateShortcut,
                onImportUpdate = onImportUpdate,
                onImportResourcePack = onImportResourcePack,
            )
        }
    }
}

@Composable
private fun GameContextMenu(
    expanded: Boolean,
    onDismissRequest: () -> Unit,
    onIsFavoriteChanged: (Boolean) -> Unit,
    onEditGameProfile: () -> Unit,
    onRemoveShaderCaches: () -> Unit,
    onAboutTitle: () -> Unit,
    onCreateShortcut: () -> Unit,
    onImportUpdate: () -> Unit,
    onImportResourcePack: () -> Unit,
    game: Game,
) {
    @Composable
    fun GameContextMenuItem(
        onClick: () -> Unit,
        text: String,
        enabled: Boolean = true,
        trailingIcon: @Composable (() -> Unit)? = null,
    ) {
        DropdownMenuItem(
            enabled = enabled,
            onClick = {
                onDismissRequest()
                onClick()
            },
            text = {
                Text(text = text)
            },
            trailingIcon = trailingIcon,
        )
    }
    DropdownMenu(expanded = expanded, onDismissRequest = onDismissRequest) {
        val gameTitleHasCaches = rememberSaveable {
            NativeGameTitles.titleHasShaderCacheFiles(game.titleId)
        }
        GameContextMenuItem(
            onClick = onImportUpdate,
            text = tr("Import update"),
        )
        GameContextMenuItem(
            onClick = onImportResourcePack,
            text = tr("Import resource pack"),
        )
        GameContextMenuItem(
            onClick = { onIsFavoriteChanged(!game.isFavorite) },
            text = tr("Favorite"),
            trailingIcon = { Checkbox(checked = game.isFavorite, onCheckedChange = null) },
        )
        GameContextMenuItem(
            onClick = onEditGameProfile,
            text = tr("Edit game profile"),
        )
        GameContextMenuItem(
            enabled = gameTitleHasCaches,
            onClick = onRemoveShaderCaches,
            text = tr("Remove shader caches")
        )
        GameContextMenuItem(
            onClick = onAboutTitle,
            text = tr("About title"),
        )
        GameContextMenuItem(
            onClick = onCreateShortcut,
            text = tr("Create shortcut"),
        )
    }
}

@Composable
private fun GameListToolBarActionsMenu(
    openAndWellUFolder: () -> Unit,
    shareLogFile: () -> Unit,
    importGames: () -> Unit,
    goToSettings: () -> Unit,
    goToTitleManager: () -> Unit,
    goToGraphicPacks: () -> Unit,
    goToAboutAndWellU: () -> Unit,
) {
    var expandMenu by remember { mutableStateOf(false) }

    @Composable
    fun DropdownMenuItem(onClick: () -> Unit, text: String) {
        MaterialDropdownMenuItem(
            onClick = {
                onClick()
                expandMenu = false
            },
            text = { Text(text) },
        )
    }
    IconButton(
        modifier = Modifier.padding(end = 8.dp),
        onClick = { expandMenu = true },
    ) {
        Icon(
            painter = painterResource(R.drawable.ic_more_vert),
            contentDescription = null
        )
    }

    DropdownMenu(
        expanded = expandMenu,
        onDismissRequest = { expandMenu = false }
    ) {
        DropdownMenuItem(
            onClick = importGames,
            text = tr("Import games and patches")
        )
        DropdownMenuItem(
            onClick = goToSettings,
            text = tr("Settings")
        )
        DropdownMenuItem(
            onClick = goToGraphicPacks,
            text = tr("Graphic packs")
        )
        DropdownMenuItem(
            onClick = goToTitleManager,
            text = tr("Title manager")
        )
        DropdownMenuItem(
            onClick = openAndWellUFolder,
            text = tr("Open AndWellU folder")
        )
        DropdownMenuItem(
            onClick = shareLogFile,
            text = tr("Share log file"),
        )
        DropdownMenuItem(
            onClick = goToAboutAndWellU,
            text = tr("About AndWellU"),
        )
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
                    Text(tr("Choose folder"))
                }
                TextButton(
                    modifier = Modifier.fillMaxWidth(),
                    onClick = onPickZip,
                ) {
                    Text(tr("Choose ZIP archive"))
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Text(tr("Cancel"))
            }
        },
    )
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
