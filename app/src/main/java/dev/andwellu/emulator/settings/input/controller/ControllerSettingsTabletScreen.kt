package dev.andwellu.emulator.settings.input.controller

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.TabletSidebarEntry
import dev.andwellu.emulator.common.ui.components.TabletTwoPaneLayout
import dev.andwellu.emulator.common.ui.localization.tr

@Composable
fun ControllerSettingsTabletScreen(
    navigateBack: () -> Unit,
    viewModel: ControllersViewModel,
    navigationIconRes: Int = R.drawable.ic_arrow_back,
) {
    var selectedTab by rememberSaveable { mutableIntStateOf(0) }
    val tabTitles = listOf(
        tr("Connected controllers"),
        tr("Controller mapping"),
        tr("Calibration"),
    )
    val tabIcons = listOf(
        R.drawable.ic_controller,
        R.drawable.ic_tune,
        R.drawable.ic_track_changes,
    )

    TabletTwoPaneLayout(
        title = tr("Controller settings"),
        onBack = navigateBack,
        entries = tabTitles.mapIndexed { index, title ->
            TabletSidebarEntry(iconRes = tabIcons[index], label = title)
        },
        selectedIndex = selectedTab,
        onSelect = { selectedTab = it },
        navigationIconRes = navigationIconRes,
        modifier = Modifier.fillMaxSize(),
    ) {
        Column(modifier = Modifier.fillMaxSize()) {
            ControllerSettingsTabContent(
                viewModel = viewModel,
                selectedTab = selectedTab,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
            )
        }
    }
}