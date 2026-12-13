package io.github.oguzkarcan.entrynav2installer

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.Phone
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.lifecycle.viewmodel.compose.viewModel
import io.github.oguzkarcan.entrynav2installer.ui.androidauto.AndroidAutoScreen
import io.github.oguzkarcan.entrynav2installer.ui.carplay.CarPlayScreen
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import io.github.oguzkarcan.entrynav2installer.ui.common.HostKeyDialogs
import io.github.oguzkarcan.entrynav2installer.ui.help.HelpScreen
import io.github.oguzkarcan.entrynav2installer.ui.network.NetworkSpikeScreen
import io.github.oguzkarcan.entrynav2installer.ui.ssh.SshTabScreen
import io.github.oguzkarcan.entrynav2installer.ui.theme.EntryNav2InstallerTheme

enum class AppTab(
    val label: String,
    val icon: ImageVector,
) {
    CARPLAY("CarPlay", Icons.Default.PlayArrow),
    ANDROID_AUTO("Android Auto", Icons.Default.Phone),
    SSH("SSH", Icons.Default.Build),
}

private enum class TopOverlay {
    NONE,
    NETWORK_DIAGNOSTICS,
    HELP,
}

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            EntryNav2InstallerTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    InstallerRoot()
                }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun InstallerRoot(
    connectionViewModel: ConnectionViewModel = viewModel(),
) {
    var selectedTab by rememberSaveable { mutableStateOf(AppTab.CARPLAY) }
    var activeOverlay by rememberSaveable { mutableStateOf(TopOverlay.NONE) }
    val connectionState by connectionViewModel.uiState.collectAsState()

    HostKeyDialogs(
        state = connectionState,
        onDismissChangedAlert = connectionViewModel::dismissHostKeyChangedAlert,
        onForgetHostKey = connectionViewModel::forgetHostKeyForCurrentHost,
    )

    Scaffold(
        topBar = {
            TopAppBar(
                title = {
                    Text(
                        when (activeOverlay) {
                            TopOverlay.NONE -> "EntryNav2 Installer"
                            TopOverlay.NETWORK_DIAGNOSTICS -> "ENET Network Diagnostics"
                            TopOverlay.HELP -> "Offline Help"
                        },
                    )
                },
                navigationIcon = {
                    if (activeOverlay != TopOverlay.NONE) {
                        IconButton(onClick = { activeOverlay = TopOverlay.NONE }) {
                            Icon(
                                imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                                contentDescription = "Back",
                            )
                        }
                    }
                },
                actions = {
                    TextButton(
                        onClick = {
                            activeOverlay = if (activeOverlay == TopOverlay.HELP) {
                                TopOverlay.NONE
                            } else {
                                TopOverlay.HELP
                            }
                        },
                    ) {
                        Text(if (activeOverlay == TopOverlay.HELP) "Close" else "Help")
                    }
                    IconButton(
                        onClick = {
                            activeOverlay = if (activeOverlay == TopOverlay.NETWORK_DIAGNOSTICS) {
                                TopOverlay.NONE
                            } else {
                                TopOverlay.NETWORK_DIAGNOSTICS
                            }
                        },
                    ) {
                        Icon(
                            imageVector = Icons.Default.Info,
                            contentDescription = "Network diagnostics",
                        )
                    }
                },
            )
        },
        bottomBar = {
            if (activeOverlay == TopOverlay.NONE) {
                NavigationBar {
                    AppTab.entries.forEach { tab ->
                        NavigationBarItem(
                            selected = selectedTab == tab,
                            onClick = { selectedTab = tab },
                            icon = { Icon(tab.icon, contentDescription = tab.label) },
                            label = { Text(tab.label) },
                        )
                    }
                }
            }
        },
    ) { innerPadding ->
        when (activeOverlay) {
            TopOverlay.NETWORK_DIAGNOSTICS -> NetworkSpikeScreen(modifier = Modifier.padding(innerPadding))
            TopOverlay.HELP -> HelpScreen(modifier = Modifier.padding(innerPadding))
            TopOverlay.NONE -> when (selectedTab) {
                AppTab.CARPLAY -> CarPlayScreen(
                    connectionViewModel = connectionViewModel,
                    modifier = Modifier.padding(innerPadding),
                )

                AppTab.ANDROID_AUTO -> AndroidAutoScreen(
                    connectionViewModel = connectionViewModel,
                    modifier = Modifier.padding(innerPadding),
                )

                AppTab.SSH -> SshTabScreen(
                    connectionViewModel = connectionViewModel,
                    modifier = Modifier.padding(innerPadding),
                )
            }
        }
    }
}
