package io.github.oguzkarcan.entrynav2installer.ui.help

import android.content.Intent
import android.net.Uri
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.ui.common.IGNITION_WARNING_TEXT

private const val CAR_VISIT_DOC_URL =
    "https://github.com/oguzkarcan/EntryNav2-CarPlay/blob/main/docs/CAR_VISIT.md"

data class HelpTopic(
    val title: String,
    val body: String,
    val commands: String? = null,
    val docUrl: String? = null,
    val docLabel: String? = null,
)

object OfflineHelpContent {
    val topics: List<HelpTopic> = listOf(
        HelpTopic(
            title = "No Ethernet adapter detected",
            body = "1. Use a USB-C / OTG Ethernet adapter with a chipset supported by Android's kernel " +
                "(Realtek RTL8153 or ASIX AX88179 are most reliable).\n" +
                "2. Plug the ENET cable firmly into the BMW OBD-II port and turn the ignition ON " +
                "(the head unit's Ethernet link stays down while the car is asleep).\n" +
                "3. Open ENET & Tethering Diagnostics (top-bar Info icon) to verify whether Android sees " +
                "an eth0/usb0 interface.",
        ),
        HelpTopic(
            title = "Link up, no IPv4 address",
            body = "BMW ENET does not run a DHCP server. Desktop OSes fall back to link-local IPv4 " +
                "(169.254.x.x/16), but many Android phones leave Ethernet without an IPv4 address.\n\n" +
                "Recommended fix (Ethernet tethering):\n" +
                "• Tap 'Tethering settings' on the Connection Card and enable 'Ethernet tethering'.\n" +
                "• Your phone now runs DHCP on the ENET cable. Wait 5–10 seconds, return here, tap " +
                "'Refresh IP', then tap 'Find head unit'.\n\n" +
                "Alternative (Static IP, if your phone's Settings supports it):\n" +
                "• Settings -> Network & internet -> Ethernet -> Static IP: 169.254.1.10, prefix 16 " +
                "(netmask 255.255.0.0), gateway blank.",
        ),
        HelpTopic(
            title = "TCP port 22 closed / unreachable",
            body = "• Wait 1–2 minutes after turning ignition ON so HU_ENTRYNAV2 finishes booting.\n" +
                "• When using Ethernet tethering, the head unit leases a DHCP address instead of " +
                "169.254.1.0 — tap 'Find head unit' so the app checks 169.254.1.0, /proc/net/arp " +
                "neighbours, and the tethered /24 subnet.\n" +
                "• Disconnect any active VPN on the phone if it intercepts local subnet routes.\n" +
                "• Confirm SSH root access is enabled on your head unit (this app is an installer only " +
                "and does not unlock SSH).",
        ),
        HelpTopic(
            title = "Wrong password (SSH auth failed)",
            body = "• Verify User is 'root' and tap 'Show' on the password field to check for typos, " +
                "auto-capitalization, or trailing spaces.\n" +
                "• Root passwords are never bundled in this app or repository.\n" +
                "• If you previously checked 'Remember (Keystore)' with an outdated password, uncheck " +
                "it (this immediately deletes the stored password) and enter the new one.",
        ),
        HelpTopic(
            title = "SSH Host Key Changed warning",
            body = "On first connection, the app pins the head unit's SHA-256 SSH host key (TOFU). " +
                "If the key later changes, the connection is refused to protect against connecting to " +
                "an unexpected device.\n" +
                "• Only clear the stored key if you intentionally connected to a different car/head " +
                "unit or re-flashed the unit's SSH keys.\n" +
                "• Open 'Advanced' on the Connection Card and tap 'Forget stored host key' (or tap " +
                "'Forget old key' in the alert), then reconnect and verify the fingerprint.",
        ),
        HelpTopic(
            title = "@block compatibility check meanings",
            body = "carplayd --compat emits @ok, @info, @warn, and @block lines. Any @block line keeps " +
                "the Install button disabled so you do not write incompatible binaries to flash:\n\n" +
                "• libxsvideo / libasound / libvmostclient / libdrm: required head-unit shared library " +
                "missing or incompatible symbol set — do not install.\n" +
                "• hmi_abi: HmiMain3D plugin ABI mismatch — installing risks crashing iDrive.\n" +
                "• tap (/dev/net/tun) or usbfs (/dev/bus/usb): kernel node unavailable for wired CarPlay.\n" +
                "• data_dir: /var/local/data/CarPlay not writable.\n" +
                "• alps / uuid / spp: Bluetooth ALPS SPP layout does not match wireless CarPlay. " +
                "Wired USB CarPlay may still work (verify in SSH with '--compat --wired').\n" +
                "• mfi: disabled by default (@info|mfi|disabled); wired CarPlay defaults to /dev/i2c-0:0x10.\n\n" +
                "If you hit @block, tap 'Export diagnostic report' in CarPlay Diagnostics to share a " +
                "redacted report with the project maintainer.",
            docUrl = CAR_VISIT_DOC_URL,
            docLabel = "Open docs/CAR_VISIT.md (online)",
        ),
        HelpTopic(
            title = "How to undo: kill switch, crash guard, and uninstall",
            body = "You can always recover without reflashing:\n\n" +
                "1. Immediate stop (Kill switch, no / remount):\n" +
                "   Tap 'Kill switch' on the CarPlay tab. This creates /var/local/data/CarPlay/killswitch " +
                "and /tmp/entry-carplay-service/STOP so carplayd stops immediately. To re-enable later, " +
                "tap 'Undo kill switch' in CarPlay Diagnostics.\n\n" +
                "2. Crash-loop guard:\n" +
                "   If carplayd crashes 3 times in 120 seconds, it disables itself until reboot. Reboot " +
                "the head unit or clear the guard files via the SSH tab.\n\n" +
                "3. Full byte-for-byte uninstall:\n" +
                "   Tap 'Uninstall' on the CarPlay tab (dry-run -> confirm -> uninstall -> systemctl reboot). " +
                "The uninstall script lives persistently in /var/local/data/CarPlay/.install-backup/ so it " +
                "still works after reboot wipes /tmp.\n\n" +
                "4. Frozen iDrive screen:\n" +
                "   Hold the iDrive volume/power knob for ~30 seconds to force a head-unit reboot. " +
                "Note that normal ignition off/on does NOT reboot HU_ENTRYNAV2.",
            commands = "# Undo kill switch:\n" +
                "rm -f /var/local/data/CarPlay/killswitch\n\n" +
                "# Reset crash-loop guard:\n" +
                "rm -f /tmp/entry-carplay-crash-guard /tmp/entry-carplay-disabled-until-reboot \\\n" +
                "      /var/local/data/CarPlay/app-guard /var/local/data/CarPlay/bootguard\n\n" +
                "# Full uninstall + reboot:\n" +
                "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run\n" +
                "sh /var/local/data/CarPlay/.install-backup/uninstall.sh\n" +
                "systemctl reboot",
        ),
    )
}

@Composable
fun HelpScreen(
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current

    Column(
        modifier = modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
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
                text = IGNITION_WARNING_TEXT,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(12.dp),
            )
        }

        Text(
            text = "Offline Troubleshooting Guide",
            style = MaterialTheme.typography.titleLarge,
        )
        Text(
            text = "All troubleshooting guidance below is bundled inside the app and works completely offline at the car.",
            style = MaterialTheme.typography.bodySmall,
        )

        OfflineHelpContent.topics.forEach { topic ->
            Card(modifier = Modifier.fillMaxWidth()) {
                Column(
                    modifier = Modifier.padding(14.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = topic.title,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = topic.body,
                        style = MaterialTheme.typography.bodySmall,
                    )
                    topic.commands?.let { cmdText ->
                        Card(
                            colors = CardDefaults.cardColors(
                                containerColor = MaterialTheme.colorScheme.surfaceVariant,
                            ),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = cmdText,
                                fontFamily = FontFamily.Monospace,
                                style = MaterialTheme.typography.bodySmall,
                                modifier = Modifier.padding(10.dp),
                            )
                        }
                    }
                    if (topic.docUrl != null && topic.docLabel != null) {
                        OutlinedButton(
                            onClick = {
                                runCatching {
                                    context.startActivity(
                                        Intent(Intent.ACTION_VIEW, Uri.parse(topic.docUrl)),
                                    )
                                }
                            },
                        ) {
                            Text(topic.docLabel)
                        }
                    }
                }
            }
        }
    }
}
