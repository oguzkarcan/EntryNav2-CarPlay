package io.github.oguzkarcan.entrynav2installer.ssh

import android.content.Context
import android.content.SharedPreferences
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.security.KeyStore
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

data class EncryptedSecret(
    val iv: ByteArray,
    val ciphertext: ByteArray,
)

interface CredentialPersistence {
    fun getBoolean(key: String, defaultValue: Boolean): Boolean
    fun getString(key: String): String?
    fun writeEncrypted(remember: Boolean, ivB64: String, ciphertextB64: String)
    fun clearAll()
}

interface PasswordCipher {
    fun encrypt(plaintext: ByteArray): EncryptedSecret
    fun decrypt(secret: EncryptedSecret): ByteArray
    fun deleteKey()
}

class SharedPrefsCredentialPersistence(
    private val prefs: SharedPreferences,
) : CredentialPersistence {
    override fun getBoolean(key: String, defaultValue: Boolean): Boolean =
        prefs.getBoolean(key, defaultValue)

    override fun getString(key: String): String? =
        prefs.getString(key, null)

    override fun writeEncrypted(remember: Boolean, ivB64: String, ciphertextB64: String) {
        prefs.edit()
            .putBoolean(CredentialStore.KEY_REMEMBER, remember)
            .putString(CredentialStore.KEY_IV, ivB64)
            .putString(CredentialStore.KEY_CIPHERTEXT, ciphertextB64)
            .commit()
    }

    override fun clearAll() {
        prefs.edit()
            .remove(CredentialStore.KEY_REMEMBER)
            .remove(CredentialStore.KEY_IV)
            .remove(CredentialStore.KEY_CIPHERTEXT)
            .clear()
            .commit()
    }
}

class AndroidKeystorePasswordCipher : PasswordCipher {
    override fun encrypt(plaintext: ByteArray): EncryptedSecret {
        val key = getOrCreateKey()
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.ENCRYPT_MODE, key)
        val ciphertext = cipher.doFinal(plaintext)
        return EncryptedSecret(iv = cipher.iv, ciphertext = ciphertext)
    }

    override fun decrypt(secret: EncryptedSecret): ByteArray {
        val key = getOrCreateKey()
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(GCM_TAG_BITS, secret.iv))
        return cipher.doFinal(secret.ciphertext)
    }

    override fun deleteKey() {
        runCatching {
            val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
            if (ks.containsAlias(KEY_ALIAS)) {
                ks.deleteEntry(KEY_ALIAS)
            }
        }
    }

    private fun getOrCreateKey(): SecretKey {
        val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
        val existing = ks.getKey(KEY_ALIAS, null) as? SecretKey
        if (existing != null) return existing

        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE)
        val spec = KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .build()
        generator.init(spec)
        return generator.generateKey()
    }

    companion object {
        private const val ANDROID_KEYSTORE = "AndroidKeyStore"
        private const val KEY_ALIAS = "entrynav2_ssh_password_aes_gcm"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
        private const val GCM_TAG_BITS = 128
    }
}

/**
 * Optional password persistence backed strictly by Android Keystore AES-256-GCM.
 * Nothing is ever written unless the user explicitly ticks "Remember (Keystore)",
 * and turning "Remember" off immediately deletes the stored ciphertext and Keystore key.
 */
class CredentialStore internal constructor(
    private val persistence: CredentialPersistence,
    private val cipher: PasswordCipher,
) {
    constructor(context: Context) : this(
        persistence = SharedPrefsCredentialPersistence(
            context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE),
        ),
        cipher = AndroidKeystorePasswordCipher(),
    )

    fun isRemembered(): Boolean = persistence.getBoolean(KEY_REMEMBER, false)

    fun loadPassword(): String? {
        if (!isRemembered()) return null
        val ivB64 = persistence.getString(KEY_IV) ?: return null
        val ctB64 = persistence.getString(KEY_CIPHERTEXT) ?: return null
        return runCatching {
            val iv = Base64.getDecoder().decode(ivB64)
            val ct = Base64.getDecoder().decode(ctB64)
            val plaintext = cipher.decrypt(EncryptedSecret(iv = iv, ciphertext = ct))
            String(plaintext, Charsets.UTF_8)
        }.getOrNull()
    }

    fun savePassword(password: String) {
        if (password.isEmpty()) {
            clearPassword()
            return
        }
        val encrypted = cipher.encrypt(password.toByteArray(Charsets.UTF_8))
        val encoder = Base64.getEncoder()
        persistence.writeEncrypted(
            remember = true,
            ivB64 = encoder.encodeToString(encrypted.iv),
            ciphertextB64 = encoder.encodeToString(encrypted.ciphertext),
        )
    }

    /**
     * Toggles the "Remember" preference. When [remember] is `false`, deletes the stored
     * password and Keystore key immediately.
     */
    fun setRemembered(remember: Boolean, currentPassword: String) {
        if (!remember) {
            clearPassword()
        } else if (currentPassword.isNotEmpty()) {
            savePassword(currentPassword)
        }
    }

    /**
     * Immediately deletes the stored ciphertext, IV, remember flag, and Keystore key alias.
     */
    fun clearPassword() {
        persistence.clearAll()
        cipher.deleteKey()
    }

    companion object {
        const val PREFS_NAME = "entrynav2_credentials"
        const val PREFS_FILE_NAME = "$PREFS_NAME.xml"
        internal const val KEY_REMEMBER = "remember_password"
        internal const val KEY_IV = "password_iv"
        internal const val KEY_CIPHERTEXT = "password_ct"
    }
}
