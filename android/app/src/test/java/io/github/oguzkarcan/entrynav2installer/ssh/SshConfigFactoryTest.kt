package io.github.oguzkarcan.entrynav2installer.ssh

import org.junit.Assert.assertTrue
import org.junit.Test

class SshConfigFactoryTest {
    @Test
    fun legacyAlgorithmsAreEnabledAfterModernDefaults() {
        val config = SshConfigFactory.create()

        val kexNames = config.keyExchangeFactories.map { it.name }
        assertTrue("diffie-hellman-group14-sha1 missing", "diffie-hellman-group14-sha1" in kexNames)
        assertTrue("diffie-hellman-group1-sha1 missing", "diffie-hellman-group1-sha1" in kexNames)
        assertTrue(
            "modern KEX must precede diffie-hellman-group1-sha1",
            kexNames.indexOf("diffie-hellman-group14-sha256") in 0 until kexNames.indexOf("diffie-hellman-group1-sha1"),
        )

        val cipherNames = config.cipherFactories.map { it.name }
        assertTrue("aes128-cbc missing", "aes128-cbc" in cipherNames)
        assertTrue(
            "aes128-ctr must precede aes128-cbc",
            cipherNames.indexOf("aes128-ctr") in 0 until cipherNames.indexOf("aes128-cbc"),
        )

        val keyAlgNames = config.keyAlgorithms.map { it.name }
        assertTrue("ssh-rsa missing", "ssh-rsa" in keyAlgNames)
        assertTrue(
            "rsa-sha2-256 must precede ssh-rsa",
            keyAlgNames.indexOf("rsa-sha2-256") in 0 until keyAlgNames.indexOf("ssh-rsa"),
        )
    }
}
