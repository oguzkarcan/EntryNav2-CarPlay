package io.github.oguzkarcan.entrynav2installer.ssh

import com.hierynomus.sshj.key.KeyAlgorithms
import com.hierynomus.sshj.transport.cipher.BlockCiphers
import com.hierynomus.sshj.transport.kex.DHGroups
import com.hierynomus.sshj.transport.mac.Macs
import net.schmizz.sshj.DefaultConfig
import net.schmizz.sshj.common.Factory
import net.schmizz.sshj.common.SecurityUtils
import net.schmizz.sshj.transport.kex.DHGexSHA1
import org.bouncycastle.jce.provider.BouncyCastleProvider
import java.security.Security

/**
 * Configures sshj with full BouncyCastle (replacing Android's stripped built-in BC provider)
 * and ensures legacy KEX, cipher, MAC and host-key algorithms are enabled AFTER modern defaults
 * so old HU_ENTRYNAV2 OpenSSH/Dropbear daemons can connect without downgrading modern servers.
 */
object SshConfigFactory {
    @Volatile
    private var bcInitialized = false

    fun ensureBouncyCastle() {
        if (bcInitialized) return
        synchronized(this) {
            if (bcInitialized) return
            val existing = Security.getProvider(BouncyCastleProvider.PROVIDER_NAME)
            if (existing == null || existing.javaClass.name != BouncyCastleProvider::class.java.name) {
                Security.removeProvider(BouncyCastleProvider.PROVIDER_NAME)
                Security.insertProviderAt(BouncyCastleProvider(), 1)
            }
            SecurityUtils.setRegisterBouncyCastle(true)
            SecurityUtils.setSecurityProvider(BouncyCastleProvider.PROVIDER_NAME)
            bcInitialized = true
        }
    }

    fun create(): DefaultConfig {
        ensureBouncyCastle()
        val config = DefaultConfig()

        config.keyExchangeFactories = placeLegacyAfterModern(
            current = config.keyExchangeFactories,
            legacy = listOf(
                DHGroups.Group14SHA1(),
                DHGexSHA1.Factory(),
                DHGroups.Group1SHA1(),
            ),
        )

        config.cipherFactories = placeLegacyAfterModern(
            current = config.cipherFactories,
            legacy = listOf(
                BlockCiphers.AES128CBC(),
                BlockCiphers.AES192CBC(),
                BlockCiphers.AES256CBC(),
                BlockCiphers.TripleDESCBC(),
            ),
        )

        config.keyAlgorithms = placeLegacyAfterModern(
            current = config.keyAlgorithms,
            legacy = listOf(
                KeyAlgorithms.SSHRSA(),
                KeyAlgorithms.SSHDSA(),
            ),
        )

        config.macFactories = placeLegacyAfterModern(
            current = config.macFactories,
            legacy = listOf(
                Macs.HMACSHA1(),
            ),
        )

        return config
    }

    private fun <T> placeLegacyAfterModern(
        current: List<Factory.Named<T>>,
        legacy: List<Factory.Named<T>>,
    ): List<Factory.Named<T>> {
        val legacyNames = legacy.map { it.name }.toSet()
        val modern = current.filterNot { it.name in legacyNames }
        return modern + legacy
    }
}
