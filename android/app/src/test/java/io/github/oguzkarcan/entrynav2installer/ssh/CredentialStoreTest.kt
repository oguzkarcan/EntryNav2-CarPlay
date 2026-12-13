package io.github.oguzkarcan.entrynav2installer.ssh

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

class CredentialStoreTest {
    private class InMemoryCredentialPersistence : CredentialPersistence {
        val booleans = LinkedHashMap<String, Boolean>()
        val strings = LinkedHashMap<String, String>()

        override fun getBoolean(key: String, defaultValue: Boolean): Boolean =
            booleans[key] ?: defaultValue

        override fun getString(key: String): String? = strings[key]

        override fun writeEncrypted(remember: Boolean, ivB64: String, ciphertextB64: String) {
            booleans[CredentialStore.KEY_REMEMBER] = remember
            strings[CredentialStore.KEY_IV] = ivB64
            strings[CredentialStore.KEY_CIPHERTEXT] = ciphertextB64
        }

        override fun clearAll() {
            booleans.clear()
            strings.clear()
        }

        fun isEmpty(): Boolean = booleans.isEmpty() && strings.isEmpty()
    }

    private class InMemoryAesGcmCipher : PasswordCipher {
        private var key: SecretKey? = null
        var deleteCount: Int = 0

        private fun getOrCreate(): SecretKey {
            key?.let { return it }
            val gen = KeyGenerator.getInstance("AES")
            gen.init(256)
            return gen.generateKey().also { key = it }
        }

        override fun encrypt(plaintext: ByteArray): EncryptedSecret {
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.ENCRYPT_MODE, getOrCreate())
            return EncryptedSecret(iv = cipher.iv, ciphertext = cipher.doFinal(plaintext))
        }

        override fun decrypt(secret: EncryptedSecret): ByteArray {
            val k = key ?: error("Key deleted")
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, k, GCMParameterSpec(128, secret.iv))
            return cipher.doFinal(secret.ciphertext)
        }

        override fun deleteKey() {
            key = null
            deleteCount++
        }
    }

    @Test
    fun turningRememberOffImmediatelyDeletesStoredPasswordAndKey() {
        val persistence = InMemoryCredentialPersistence()
        val cipher = InMemoryAesGcmCipher()
        val store = CredentialStore(persistence, cipher)

        assertFalse(store.isRemembered())
        assertNull(store.loadPassword())

        // Turn Remember ON -> saves encrypted secret (never plaintext)
        store.setRemembered(remember = true, currentPassword = "my-car-root-password")
        assertTrue(store.isRemembered())
        assertEquals("my-car-root-password", store.loadPassword())
        assertFalse(persistence.strings.values.any { it.contains("my-car-root-password") })

        // Turn Remember OFF -> deletes persisted ciphertext, IV, flag, and Keystore key at once
        store.setRemembered(remember = false, currentPassword = "my-car-root-password")
        assertFalse(store.isRemembered())
        assertNull(store.loadPassword())
        assertTrue("Persisted storage must be completely empty after Remember=false", persistence.isEmpty())
        assertEquals(1, cipher.deleteCount)
    }

    @Test
    fun savingEmptyPasswordDeletesStoredSecret() {
        val persistence = InMemoryCredentialPersistence()
        val cipher = InMemoryAesGcmCipher()
        val store = CredentialStore(persistence, cipher)

        store.savePassword("secret123")
        assertEquals("secret123", store.loadPassword())

        store.savePassword("")
        assertFalse(store.isRemembered())
        assertNull(store.loadPassword())
        assertTrue(persistence.isEmpty())
        assertEquals(1, cipher.deleteCount)
    }

    @Test
    fun backupRulesXmlFilesExcludeCredentialAndHostKeyStores() {
        val xmlDir = File("src/main/res/xml")
        val backupRules = File(xmlDir, "backup_rules.xml").readText(Charsets.UTF_8)
        val extractionRules = File(xmlDir, "data_extraction_rules.xml").readText(Charsets.UTF_8)

        val credExclude = """<exclude domain="sharedpref" path="${CredentialStore.PREFS_FILE_NAME}" />"""
        val hostExclude = """<exclude domain="file" path="${HostKeyStore.KNOWN_HOSTS_FILE_NAME}" />"""

        assertTrue("backup_rules.xml must exclude credentials", backupRules.contains(credExclude))
        assertTrue("backup_rules.xml must exclude known_hosts.tsv", backupRules.contains(hostExclude))

        // data_extraction_rules.xml must exclude both in <cloud-backup> and <device-transfer>
        val cloudSection = extractionRules.substringAfter("<cloud-backup>").substringBefore("</cloud-backup>")
        val transferSection = extractionRules.substringAfter("<device-transfer>").substringBefore("</device-transfer>")
        assertTrue("cloud-backup must exclude credentials", cloudSection.contains(credExclude))
        assertTrue("cloud-backup must exclude known_hosts.tsv", cloudSection.contains(hostExclude))
        assertTrue("device-transfer must exclude credentials", transferSection.contains(credExclude))
        assertTrue("device-transfer must exclude known_hosts.tsv", transferSection.contains(hostExclude))
    }
}
