package io.github.oguzkarcan.entrynav2installer.ssh

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.security.KeyPairGenerator

class HostKeyStoreTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun unknownHostReturnsFirstUseDecisionAndNeverAutoTrusts() {
        val store = HostKeyStore(InMemoryHostKeyStorage())

        val first = store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:aaa111")
        assertTrue(first is HostKeyDecision.UnknownFirstUse)
        // Still unknown until explicitly trusted
        assertNull(store.getStored("169.254.1.0", 22))
        val second = store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:aaa111")
        assertTrue(second is HostKeyDecision.UnknownFirstUse)
    }

    @Test
    fun trustedHostMatchesAndChangedKeyIsRefused() {
        val store = HostKeyStore(InMemoryHostKeyStorage())
        store.trust("169.254.1.0", 22, "ssh-rsa", "SHA256:aaa111")

        val ok = store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:aaa111")
        assertTrue(ok is HostKeyDecision.Trusted)

        val changed = store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:bbb222")
        assertTrue(changed is HostKeyDecision.ChangedMismatch)
        changed as HostKeyDecision.ChangedMismatch
        assertEquals("SHA256:aaa111", changed.expectedFingerprint)
        assertEquals("SHA256:bbb222", changed.actualFingerprint)
    }

    @Test
    fun keysAreIsolatedPerHostAndPort() {
        val store = HostKeyStore(InMemoryHostKeyStorage())
        store.trust("169.254.1.0", 22, "ssh-rsa", "SHA256:car1")
        store.trust("169.254.1.0", 2222, "ssh-ed25519", "SHA256:car1alt")
        store.trust("169.254.2.0", 22, "ssh-rsa", "SHA256:car2")

        assertTrue(store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:car1") is HostKeyDecision.Trusted)
        assertTrue(store.verify("169.254.1.0", 2222, "ssh-ed25519", "SHA256:car1alt") is HostKeyDecision.Trusted)
        assertTrue(store.verify("169.254.2.0", 22, "ssh-rsa", "SHA256:car2") is HostKeyDecision.Trusted)
        assertTrue(store.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:car2") is HostKeyDecision.ChangedMismatch)
    }

    @Test
    fun fileStoragePersistsAndForgetsEntries() {
        val file = File(tempFolder.root, "known_hosts.tsv")
        val store1 = HostKeyStore(FileHostKeyStorage(file))
        store1.trust("169.254.1.0", 22, "ssh-rsa", "SHA256:persisted")

        val store2 = HostKeyStore(FileHostKeyStorage(file))
        val decision = store2.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:persisted")
        assertTrue(decision is HostKeyDecision.Trusted)

        assertTrue(store2.forget("169.254.1.0", 22))
        assertFalse(store2.forget("169.254.1.0", 22))
        assertTrue(store2.verify("169.254.1.0", 22, "ssh-rsa", "SHA256:persisted") is HostKeyDecision.UnknownFirstUse)
    }

    @Test
    fun sha256FingerprintUsesOpenSshFormat() {
        val kpg = KeyPairGenerator.getInstance("RSA")
        kpg.initialize(2048)
        val kp = kpg.generateKeyPair()

        val fp = HostKeyStore.sha256Fingerprint(kp.public)
        assertTrue(fp.startsWith("SHA256:"))
        assertFalse(fp.endsWith("="))
        assertEquals(fp, HostKeyStore.sha256Fingerprint(kp.public))
    }
}
