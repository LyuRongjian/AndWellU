package dev.andwellu.emulator.settings

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.LocalHideScreenBackButton
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.settings.account.AccountSettingsScreen
import dev.andwellu.emulator.settings.audio.AudioSettingsScreen
import dev.andwellu.emulator.settings.customdrivers.CustomDriversScreen
import dev.andwellu.emulator.settings.emulatedusbdevices.EmulatedUSBDevicesSettingsScreen
import dev.andwellu.emulator.settings.gamespath.GamePathsScreen
import dev.andwellu.emulator.settings.general.GeneralSettingsScreen
import dev.andwellu.emulator.settings.graphics.GraphicsSettingsScreen
import dev.andwellu.emulator.settings.input.InputSettingsScreen
import dev.andwellu.emulator.settings.input.controller.ControllerInputSettingsScreen
import dev.andwellu.emulator.settings.input.controller.ControllersViewModel
import dev.andwellu.emulator.settings.input.device.DeviceInputSettingsScreen
import dev.andwellu.emulator.settings.input.hotkeys.HotkeySettingsScreen
import dev.andwellu.emulator.settings.inputoverlay.InputOverlaySettingsScreen
import dev.andwellu.emulator.settings.overlay.OverlaySettingsScreen

private const val DETAIL_GAME_PATHS = "game_paths"
private const val DETAIL_CUSTOM_DRIVERS = "custom_drivers"
private const val DETAIL_INPUT_OVERLAY = "input_overlay"
private const val DETAIL_DEVICE_INPUT = "device_input"
private const val DETAIL_HOTKEYS = "hotkeys"
private const val DETAIL_CONTROLLER_PREFIX = "controller:"

private enum class SettingsCategory(val titleKey: String, val iconRes: Int) {
    General("General settings", R.drawable.ic_tune),
    Input("Input settings", R.drawable.ic_controller),
    Graphics("Graphics settings", R.drawable.ic_palette),
    Audio("Audio settings", R.drawable.ic_volume_up),
    Overlay("Overlay settings", R.drawable.ic_layers),
    Usb("Emulated USB Devices", R.drawable.ic_usb),
    Account("Account settings", R.drawable.ic_account_circle),
}

@Composable
fun SettingsTabletScreen(navigateBack: () -> Unit) {
    var selectedCategory by rememberSaveable { mutableStateOf(SettingsCategory.General) }
    var detail by rememberSaveable { mutableStateOf("") }

    BackHandler(enabled = detail.isNotEmpty()) {
        detail = ""
    }

    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        val sidebarWidth = (maxWidth * 0.34f).coerceIn(250.dp, 340.dp)

        Row(modifier = Modifier.fillMaxSize()) {
            Surface(
                color = MaterialTheme.colorScheme.surfaceContainer,
                modifier = Modifier
                    .width(sidebarWidth)
                    .fillMaxHeight(),
            ) {
                Column(modifier = Modifier.fillMaxSize()) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(64.dp)
                            .padding(start = 4.dp, end = 12.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        IconButton(onClick = navigateBack) {
                            Icon(
                                painter = painterResource(R.drawable.ic_arrow_back),
                                contentDescription = tr("Back"),
                            )
                        }
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = tr("Settings"),
                            fontSize = 22.sp,
                            fontWeight = FontWeight.Bold,
                            color = MaterialTheme.colorScheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }

                    LazyColumn(
                        modifier = Modifier.fillMaxSize(),
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        items(SettingsCategory.entries, key = { it.name }) { category ->
                            SettingsSidebarItem(
                                iconRes = category.iconRes,
                                label = tr(category.titleKey),
                                selected = category == selectedCategory,
                                onClick = {
                                    if (category != selectedCategory) {
                                        selectedCategory = category
                                        detail = ""
                                    }
                                },
                            )
                        }
                    }
                }
            }

            VerticalDivider(
                modifier = Modifier.fillMaxHeight(),
                color = MaterialTheme.colorScheme.outlineVariant,
            )

            Box(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .background(MaterialTheme.colorScheme.background),
            ) {
                SettingsDetailPane(
                    category = selectedCategory,
                    detail = detail,
                    onDetailChange = { detail = it },
                )
            }
        }
    }
}

@Composable
private fun SettingsSidebarItem(
    iconRes: Int,
    label: String,
    selected: Boolean,
    onClick: () -> Unit,
) {
    Surface(
        onClick = onClick,
        shape = RoundedCornerShape(12.dp),
        color = if (selected) MaterialTheme.colorScheme.primaryContainer else Color.Transparent,
        contentColor = if (selected) {
            MaterialTheme.colorScheme.onPrimaryContainer
        } else {
            MaterialTheme.colorScheme.onSurfaceVariant
        },
        modifier = Modifier
            .fillMaxWidth()
            .height(46.dp),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 14.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(
                painter = painterResource(iconRes),
                contentDescription = null,
                modifier = Modifier.size(21.dp),
            )
            Spacer(Modifier.width(12.dp))
            Text(
                text = label,
                fontSize = 15.sp,
                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

@Composable
private fun SettingsDetailPane(
    category: SettingsCategory,
    detail: String,
    onDetailChange: (String) -> Unit,
) {
    val navigateBackToCategory = { onDetailChange("") }

    if (detail.isEmpty()) {
        CompositionLocalProvider(LocalHideScreenBackButton provides true) {
            when (category) {
                SettingsCategory.General -> GeneralSettingsScreen(
                    navigateBack = {},
                    goToGamePathsSettings = { onDetailChange(DETAIL_GAME_PATHS) },
                )

                SettingsCategory.Input -> InputSettingsScreen(
                    navigateBack = {},
                    goToInputOverlaySettings = { onDetailChange(DETAIL_INPUT_OVERLAY) },
                    goToControllerSettings = { index ->
                        onDetailChange("$DETAIL_CONTROLLER_PREFIX$index")
                    },
                    goToHostInputSettings = { onDetailChange(DETAIL_DEVICE_INPUT) },
                    goToHotkeySettings = { onDetailChange(DETAIL_HOTKEYS) },
                )

                SettingsCategory.Graphics -> GraphicsSettingsScreen(
                    navigateBack = {},
                    goToCustomDriversSettings = { onDetailChange(DETAIL_CUSTOM_DRIVERS) },
                )

                SettingsCategory.Audio -> AudioSettingsScreen(navigateBack = {})
                SettingsCategory.Overlay -> OverlaySettingsScreen(navigateBack = {})
                SettingsCategory.Usb -> EmulatedUSBDevicesSettingsScreen(navigateBack = {})
                SettingsCategory.Account -> AccountSettingsScreen(navigateBack = {})
            }
        }
        return
    }

    when {
        detail == DETAIL_GAME_PATHS -> GamePathsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_CUSTOM_DRIVERS -> CustomDriversScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_INPUT_OVERLAY -> InputOverlaySettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_DEVICE_INPUT -> DeviceInputSettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_HOTKEYS -> HotkeySettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail.startsWith(DETAIL_CONTROLLER_PREFIX) -> {
            val controllerIndex = detail.removePrefix(DETAIL_CONTROLLER_PREFIX).toIntOrNull()
            if (controllerIndex != null) {
                val extras = remember(controllerIndex) {
                    MutableCreationExtras().apply {
                        set(ControllersViewModel.CONTROLLER_INDEX_KEY, controllerIndex)
                    }
                }
                ControllerInputSettingsScreen(
                    navigateBack = navigateBackToCategory,
                    controllerIndex = controllerIndex,
                    viewModel = viewModel(
                        key = "tablet_controller_settings_$controllerIndex",
                        factory = ControllersViewModel.Factory,
                        extras = extras,
                    ),
                )
            }
        }

        else -> Unit
    }
}