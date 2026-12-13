package io.github.oguzkarcan.entrynav2installer

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.Phone
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.ui.network.NetworkSpikeScreen
import io.github.oguzkarcan.entrynav2installer.ui.theme.EntryNav2InstallerTheme

enum class AppTab(
    val label: String,
    val icon: ImageVector,
) {
    CARPLAY("CarPlay", Icons.Default.PlayArrow),
    ANDROID_AUTO("Android Auto", Icons.Default.Phone),
    SSH("SSH", Icons.Default.Build),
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
private fun InstallerRoot() {
    var selectedTab by rememberSaveable { mutableStateOf(AppTab.CARPLAY) }
    var showNetworkDiagnostics by rememberSaveable { mutableStateOf(false) }

    Scaffold(
        topBar = {
            TopAppBar(
                title = {
                    Text(
                        if (showNetworkDiagnostics) "ENET Network Diagnostics" else "EntryNav2 Installer",
                    )
                },
                actions = {
                    IconButton(onClick = { showNetworkDiagnostics = !showNetworkDiagnostics }) {
                        Icon(
                            imageVector = Icons.Default.Info,
                            contentDescription = "Network diagnostics",
                        )
                    }
                },
            )
        },
        bottomBar = {
            if (!showNetworkDiagnostics) {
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
        if (showNetworkDiagnostics) {
            NetworkSpikeScreen(modifier = Modifier.padding(innerPadding))
        } else {
            when (selectedTab) {
                AppTab.CARPLAY -> PlaceholderTab(
                    title = "EntryNav2-CarPlay",
                    subtitle = "Installer tab (wired up in P2–P5).",
                    modifier = Modifier.padding(innerPadding),
                )
                AppTab.ANDROID_AUTO -> PlaceholderTab(
                    title = "EntryNav2-Android-Auto",
                    subtitle = "Installer tab (wired up in P2–P6).",
                    modifier = Modifier.padding(innerPadding),
                )
                AppTab.SSH -> PlaceholderTab(
                    title = "Head Unit SSH Terminal",
                    subtitle = "Interactive PTY terminal (wired up in P2 & P7).",
                    modifier = Modifier.padding(innerPadding),
                )
            }
        }
    }
}

@Composable
private fun PlaceholderTab(
    title: String,
    subtitle: String,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier
            .fillMaxSize()
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Card(
            colors = CardDefaults.cardColors(
                containerColor = MaterialTheme.colorScheme.secondaryContainer,
            ),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Text(
                text = "Car parked, ignition on. Do not switch the ignition off during install.",
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(12.dp),
            )
        }
        Text(text = title, style = MaterialTheme.typography.titleLarge)
        Text(text = subtitle, style = MaterialTheme.typography.bodyMedium)
    }
}
