package me.magnum.melonds.impl

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import android.util.Log
import androidx.core.net.toUri
import androidx.documentfile.provider.DocumentFile
import com.google.gson.Gson
import com.google.gson.reflect.TypeToken
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.emitAll
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import me.magnum.melonds.common.romprocessors.RomFileProcessorFactory
import me.magnum.melonds.domain.model.RomScanningStatus
import me.magnum.melonds.domain.model.rom.Rom
import me.magnum.melonds.domain.model.rom.config.RomConfig
import me.magnum.melonds.domain.repositories.RomsRepository
import me.magnum.melonds.domain.repositories.SettingsRepository
import me.magnum.melonds.impl.dtos.rom.RomDto
import me.magnum.melonds.utils.FileUtils
import me.magnum.melonds.utils.SubjectSharedFlow
import java.io.File
import java.io.FileReader
import java.io.OutputStreamWriter
import java.lang.reflect.Type
import java.util.Date
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.time.Duration

class FileSystemRomsRepository(
    private val context: Context,
    private val gson: Gson,
    private val settingsRepository: SettingsRepository,
    private val romFileProcessorFactory: RomFileProcessorFactory
) : RomsRepository {

    companion object {
        private const val TAG = "FSRomsRepository"
        private const val ROM_DATA_FILE = "rom_data.json"
    }

    private val coroutineScope = CoroutineScope(Dispatchers.IO)
    private val fileAccessDispatcher = Dispatchers.IO.limitedParallelism(1)
    private val romListType: Type = object : TypeToken<List<RomDto>>(){}.type
    private val romsChannel = SubjectSharedFlow<List<Rom>>()
    private val scanningStatus = MutableStateFlow(RomScanningStatus.NOT_SCANNING)
    private val roms: ArrayList<Rom> = ArrayList()
    private var areRomsLoaded = AtomicBoolean(false)

    init {
        coroutineScope.launch {
            romsChannel.collect {
                saveRomData(it)
            }
        }

        coroutineScope.launch {
            settingsRepository.observeRomSearchDirectories().collectLatest { directories ->
                onRomSearchDirectoriesChanged(directories)
            }
        }
    }

    private fun onRomSearchDirectoriesChanged(searchDirectories: Array<Uri>) {
        // If ROMs have not been loaded yet, there's no point in searching or discarding ROMs now.
        // They will be scanned once needed
        if (!areRomsLoaded.get())
            return

        // ROMs that are still found in the new directories keep their configuration and play statistics, even if they are
        // now found through a different tree URI. ROMs that are no longer found are removed
        rescanRoms()
    }

    override fun getRoms(): Flow<List<Rom>> = flow {
        if (areRomsLoaded.compareAndSet(false, true)) {
            coroutineScope.launch(fileAccessDispatcher) {
                loadCachedRoms()
            }
        }
        emitAll(romsChannel)
    }

    override fun getRomScanningStatus(): StateFlow<RomScanningStatus> {
        return scanningStatus.asStateFlow()
    }

    override suspend fun getRomAtPath(path: String): Rom? {
        val allRoms = getRoms().first()

        allRoms.find { rom -> rom.uri.toString() == path }?.let {
            return it
        }

        val parsedUri = try { path.toUri() } catch (_: Exception) { null }
        if (parsedUri != null && (parsedUri.scheme == "content" || parsedUri.scheme == "file")) {
            getRomAtUri(parsedUri)?.let { return it }
        }

        return allRoms.find { rom ->
            val romPath = FileUtils.getAbsolutePathFromSAFUri(context, rom.uri)
            romPath == path
        }
    }

    override suspend fun getRomAtUri(uri: Uri): Rom? = withContext(fileAccessDispatcher) {
        val allRoms = getRoms().first()

        // Quick exact URI match first (no filename needed)
        allRoms.find { rom -> rom.uri == uri }?.let {
            return@withContext it
        }

        // Pre-filter by filename for performance
        val incomingFileName = DocumentFile.fromSingleUri(context, uri)?.name
        val candidateRoms = if (incomingFileName != null) {
            allRoms.filter { it.fileName == incomingFileName }
        } else {
            allRoms
        }

        // Try to find matching ROM by path, then by size (filename already pre-filtered)
        val cachedRom = findRomByPath(candidateRoms, uri)
            ?: findRomBySize(candidateRoms, uri)

        if (cachedRom != null)
            return@withContext cachedRom

        // ROM is not known. Create a new ROM from the URI
        romFileProcessorFactory.getFileRomProcessorForDocument(uri)?.getRomFromUri(uri, null)
    }

    private fun findRomByPath(roms: List<Rom>, uri: Uri): Rom? {
        val incomingPath = FileUtils.getAbsolutePathFromSingleUri(context, uri) ?: return null
        return roms.find { rom ->
            FileUtils.getAbsolutePathFromSingleUri(context, rom.uri) == incomingPath
        }
    }

    private fun findRomBySize(roms: List<Rom>, uri: Uri): Rom? {
        val incomingDoc = DocumentFile.fromSingleUri(context, uri)?.takeIf { it.exists() } ?: return null
        val incomingSize = incomingDoc.length()

        return roms.find { rom ->
            val romDoc = DocumentFile.fromSingleUri(context, rom.uri)
            romDoc?.length() == incomingSize
        }
    }

    override fun updateRomConfig(rom: Rom, romConfig: RomConfig) {
        updateRom(rom) { it.copy(config = romConfig) }
    }

    override fun setRomLastPlayed(rom: Rom, lastPlayed: Date) {
        rom.lastPlayed = lastPlayed
        // Update the ROM in the list instead of replacing it with the given one, which may be outdated (play time, config...)
        updateRom(rom) { it.copy(lastPlayed = lastPlayed) }
    }

    override fun addRomPlayTime(rom: Rom, playTime: Duration) {
        updateRom(rom) { it.copy(totalPlayTime = it.totalPlayTime + playTime) }
    }

    private inline fun updateRom(rom: Rom, update: (Rom) -> Rom) {
        synchronized(roms) {
            val romIndex = roms.indexOfFirst { it.hasSameFileAsRom(rom) }
            if (romIndex < 0)
                return

            roms[romIndex] = update(roms[romIndex])
            onRomsChanged()
        }
    }

    override fun rescanRoms() {
        coroutineScope.launch(fileAccessDispatcher) {
            scanningStatus.value = RomScanningStatus.SCANNING
            syncRomsWithSearchDirectories()
            scanningStatus.value = RomScanningStatus.NOT_SCANNING
        }
    }

    /**
     * Scans the ROM search directories, adding new ROMs and updating the ones already known. ROMs that are no longer found are
     * removed, unless some directory could not be read (e.g. its permission was revoked or the storage is not mounted). In
     * that case, ROMs are kept to avoid losing their configuration and play statistics due to a temporary failure.
     */
    private suspend fun syncRomsWithSearchDirectories() {
        val scanResult = scanRomSearchDirectories { addRom(it) }
        if (!scanResult.allDirectoriesRead)
            return

        synchronized(roms) {
            // Every ROM found was added or updated with the URI it was found with, so an exact URI match is enough here
            val foundUris = scanResult.foundRoms.mapTo(HashSet()) { it.uri }
            val removedAny = roms.removeAll { it.uri !in foundUris }
            if (removedAny) {
                onRomsChanged()
            }
        }
    }

    override fun invalidateRoms() {
        if (areRomsLoaded.compareAndSet(true, false)) {
            synchronized(roms) { roms.clear() }
        }

        val cacheFile = File(context.filesDir, ROM_DATA_FILE)
        if (cacheFile.isFile) {
            cacheFile.delete()
        }
    }

    private fun addRom(rom: Rom): Unit = synchronized(roms) {
        // The same file may be found through a different URI if the search directories changed (e.g. a parent directory was
        // picked), so match by document instead of URI to keep the ROM's configuration and statistics
        val existingRomIndex = roms.indexOfFirst { it.uri == rom.uri }.takeIf { it >= 0 }
            ?: roms.indexOfFirst { isSameDocument(it.uri, rom.uri) }
        if (existingRomIndex < 0) {
            roms.add(rom)
            onRomsChanged()
            return
        }

        val existingRom = roms[existingRomIndex]
        val updatedRom = existingRom.copy(
            name = rom.name,
            developerName = rom.developerName,
            fileName = rom.fileName,
            uri = rom.uri,
            parentTreeUri = rom.parentTreeUri,
            isDsiWareTitle = rom.isDsiWareTitle,
            retroAchievementsHash = rom.retroAchievementsHash,
        )
        if (updatedRom != existingRom) {
            roms[existingRomIndex] = updatedRom
            onRomsChanged()
        }
    }

    /**
     * Whether both URIs point to the same document. Document URIs obtained through different trees differ, but they share the
     * same document ID within the same provider.
     */
    private fun isSameDocument(first: Uri, second: Uri): Boolean {
        if (first == second) return true
        if (first.authority != second.authority) return false

        val firstDocumentId = runCatching { DocumentsContract.getDocumentId(first) }.getOrNull() ?: return false
        val secondDocumentId = runCatching { DocumentsContract.getDocumentId(second) }.getOrNull() ?: return false
        return firstDocumentId == secondDocumentId
    }

    /**
     * Must be called while holding the lock on [roms]. Emits a snapshot, since the list itself keeps being modified while
     * collectors use it.
     */
    private fun onRomsChanged() {
        romsChannel.tryEmit(roms.toList())
    }

    private suspend fun loadCachedRoms() {
        scanningStatus.value = RomScanningStatus.SCANNING

        // Show the cached ROMs right away. ROMs that no longer exist are removed by the following scan
        synchronized(roms) {
            roms.addAll(getCachedRoms())
            onRomsChanged()
        }
        syncRomsWithSearchDirectories()

        scanningStatus.value = RomScanningStatus.NOT_SCANNING
    }

    private class RomScanResult(val foundRoms: List<Rom>, val allDirectoriesRead: Boolean)

    private suspend fun scanRomSearchDirectories(onRomFound: (Rom) -> Unit): RomScanResult {
        val foundRoms = mutableListOf<Rom>()
        var allDirectoriesRead = true

        for (directory in settingsRepository.getRomSearchDirectories()) {
            val documentFile = DocumentFile.fromTreeUri(context, directory)
            if (documentFile == null || !documentFile.canRead()) {
                allDirectoriesRead = false
                continue
            }

            val wasRead = findRomFiles(documentFile) {
                foundRoms.add(it)
                onRomFound(it)
            }
            if (!wasRead) {
                allDirectoriesRead = false
            }
        }

        return RomScanResult(foundRoms, allDirectoriesRead)
    }

    /**
     * @return False if the directory, or any of its subdirectories, could not be listed
     */
    private suspend fun findRomFiles(directory: DocumentFile, onRomFound: (Rom) -> Unit): Boolean {
        val files = try {
            directory.listFiles()
        } catch (e: Exception) {
            Log.w(TAG, "Failed to list ROM directory ${directory.uri}", e)
            return false
        }

        var allRead = true
        for (file in files) {
            if (file.isDirectory) {
                if (!findRomFiles(file, onRomFound)) {
                    allRead = false
                }
                continue
            }

            romFileProcessorFactory.getFileRomProcessorForDocument(file)?.let { fileRomProcessor ->
                fileRomProcessor.getRomFromUri(file.uri, directory.uri)?.let { onRomFound(it) }
            }
        }
        return allRead
    }

    private fun getCachedRoms(): List<Rom> {
        val cacheFile = File(context.filesDir, ROM_DATA_FILE)
        if (!cacheFile.isFile) {
            return emptyList()
        }

        return runCatching {
            gson.fromJson<List<RomDto>>(FileReader(cacheFile), romListType).map {
                it.toModel()
            }
        }.getOrElse { emptyList() }
    }

    private fun saveRomData(romData: List<Rom>) {
        val cacheFile = File(context.filesDir, ROM_DATA_FILE)

        try {
            val romDtos = romData.map {
                RomDto.fromModel(it)
            }
            val romsJson = gson.toJson(romDtos)

            OutputStreamWriter(cacheFile.outputStream()).use {
                it.write(romsJson)
            }
        } catch (e: Exception) {
            Log.e(TAG, "Failed to save ROM data", e)
        }
    }
}