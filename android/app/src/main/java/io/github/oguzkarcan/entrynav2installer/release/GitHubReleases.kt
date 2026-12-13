package io.github.oguzkarcan.entrynav2installer.release

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL

data class ReleaseAsset(
    val name: String,
    val downloadUrl: String,
    val sizeBytes: Long,
)

data class ReleaseInfo(
    val tagName: String,
    val name: String,
    val htmlUrl: String,
    val publishedAt: String,
    val isPrerelease: Boolean,
    val isDraft: Boolean,
    val assets: List<ReleaseAsset>,
) {
    /** Version string with any leading `v` removed (e.g. `v1.0.0` -> `1.0.0`). */
    val cleanVersion: String
        get() = tagName.removePrefix("v").removePrefix("V")
}

/**
 * Queries GitHub REST API (unauthenticated) for releases of `owner/repo` and caches the
 * response locally so previously downloaded releases remain selectable offline at the car.
 */
class GitHubReleases(
    private val cacheDir: File? = null,
    private val apiBaseUrl: String = "https://api.github.com",
) {
    suspend fun fetchReleases(owner: String, repo: String): List<ReleaseInfo> = withContext(Dispatchers.IO) {
        val url = URL("$apiBaseUrl/repos/$owner/$repo/releases?per_page=20")
        val conn = (url.openConnection() as HttpURLConnection).apply {
            requestMethod = "GET"
            connectTimeout = 10_000
            readTimeout = 15_000
            setRequestProperty("Accept", "application/vnd.github+json")
            setRequestProperty("User-Agent", USER_AGENT)
        }
        try {
            val code = conn.responseCode
            if (code !in 200..299) {
                val err = conn.errorStream?.bufferedReader()?.readText().orEmpty().take(300)
                throw IOException("GitHub API returned HTTP $code for $owner/$repo: $err")
            }
            val body = conn.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
            saveCache(owner, repo, body)
            parseReleasesJson(body)
        } finally {
            conn.disconnect()
        }
    }

    fun loadCachedReleases(owner: String, repo: String): List<ReleaseInfo> {
        val file = cacheFile(owner, repo) ?: return emptyList()
        if (!file.isFile) return emptyList()
        return runCatching {
            parseReleasesJson(file.readText(Charsets.UTF_8))
        }.getOrDefault(emptyList())
    }

    private fun saveCache(owner: String, repo: String, rawJson: String) {
        val file = cacheFile(owner, repo) ?: return
        runCatching {
            file.parentFile?.mkdirs()
            file.writeText(rawJson, Charsets.UTF_8)
        }
    }

    private fun cacheFile(owner: String, repo: String): File? {
        val dir = cacheDir ?: return null
        val safeName = "${owner}_${repo}.json".replace(Regex("[^A-Za-z0-9._-]"), "_")
        return File(dir, safeName)
    }

    companion object {
        const val USER_AGENT = "EntryNav2-Installer-Android"

        fun parseReleasesJson(json: String): List<ReleaseInfo> {
            val trimmed = json.trim()
            if (trimmed.isEmpty()) return emptyList()
            val array = if (trimmed.startsWith("[")) {
                JSONArray(trimmed)
            } else {
                JSONArray().put(JSONObject(trimmed))
            }

            val result = mutableListOf<ReleaseInfo>()
            for (i in 0 until array.length()) {
                val obj = array.optJSONObject(i) ?: continue
                val isDraft = obj.optBoolean("draft", false)
                if (isDraft) continue
                val tagName = obj.optString("tag_name", "").trim()
                if (tagName.isEmpty()) continue
                val assetsJson = obj.optJSONArray("assets") ?: JSONArray()
                val assets = mutableListOf<ReleaseAsset>()
                for (j in 0 until assetsJson.length()) {
                    val a = assetsJson.optJSONObject(j) ?: continue
                    val name = a.optString("name", "").trim()
                    val url = a.optString("browser_download_url", "").trim()
                    if (name.isNotEmpty() && url.isNotEmpty()) {
                        assets.add(
                            ReleaseAsset(
                                name = name,
                                downloadUrl = url,
                                sizeBytes = a.optLong("size", -1L),
                            ),
                        )
                    }
                }
                result.add(
                    ReleaseInfo(
                        tagName = tagName,
                        name = obj.optString("name", tagName).ifBlank { tagName },
                        htmlUrl = obj.optString("html_url", ""),
                        publishedAt = obj.optString("published_at", ""),
                        isPrerelease = obj.optBoolean("prerelease", false),
                        isDraft = false,
                        assets = assets,
                    ),
                )
            }
            return result
        }
    }
}
