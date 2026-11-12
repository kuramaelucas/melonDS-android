package me.magnum.melonds.ui.settings

import androidx.activity.result.ActivityResultCallback
import androidx.appcompat.app.AlertDialog
import androidx.core.net.toUri
import androidx.preference.ListPreference
import androidx.preference.Preference
import androidx.preference.PreferenceFragmentCompat
import androidx.preference.PreferenceManager
import com.smp.masterswitchpreference.MasterSwitchPreference
import me.magnum.melonds.R
import me.magnum.melonds.common.DirectoryAccessValidator
import me.magnum.melonds.common.UriPermissionManager
import me.magnum.melonds.ui.settings.preferences.FirmwareBirthdayPreference
import me.magnum.melonds.ui.settings.preferences.StoragePickerPreference
import me.magnum.melonds.common.contracts.DirectoryPickerContract
import me.magnum.melonds.common.contracts.FilePickerContract
import me.magnum.melonds.extensions.addOnPreferenceChangeListener
import me.magnum.melonds.ui.settings.preferences.MacAddressPreference
import me.magnum.melonds.utils.FileUtils

class PreferenceFragmentHelper(
    private val fragment: PreferenceFragmentCompat,
    private val uriPermissionManager: UriPermissionManager,
    private val directoryAccessValidator: DirectoryAccessValidator
) {

    companion object {
        private val sBindPreferenceSummaryToValueListener = Preference.OnPreferenceChangeListener { preference, value ->
            when (preference) {
                is ListPreference -> {
                    // For list preferences, look up the correct display value in
                    // the preference's 'entries' list.
                    val index = preference.findIndexOfValue(value.toString())

                    // Set the summary to reflect the new value.
                    val summary = if (index >= 0)
                        preference.entries[index]
                    else
                        preference.context.getString(R.string.not_set)
                    preference.setSummary(summary)
                }
                is StoragePickerPreference -> {
                    if (value == null || value !is Set<*> || value.isEmpty())
                        preference.summary = preference.getContext().getString(R.string.not_set)
                    else {
                        val uris = value.mapNotNull { FileUtils.getAbsolutePathFromSAFUri(preference.context, (it as String).toUri()) }
                        preference.summary = uris.joinToString("\n")
                    }
                }
                is FirmwareBirthdayPreference -> {
                    val birthdayString = (value as String?) ?: "01/01"
                    preference.summary = birthdayString
                }
                is MasterSwitchPreference -> {
                    val isOn = (value as Boolean)
                    preference.summary = if (isOn) preference.context.getString(R.string.on) else preference.context.getString(R.string.off)
                }
                is MacAddressPreference -> {
                    val addressString = value as String?
                    preference.summary = addressString ?: preference.context.getString(R.string.not_set)
                }
                else -> {
                    // For all other preferences, set the summary to the value's
                    // simple string representation.
                    preference.summary = value.toString()
                }
            }
            true
        }
    }

    fun bindPreferenceSummaryToValue(preference: Preference?) {
        if (preference == null)
            return

        // Set the listener to watch for value changes.
        preference.addOnPreferenceChangeListener(sBindPreferenceSummaryToValueListener)

        // Trigger the listener immediately with the preference's current value. Special handling
        // for directory pickers and master switches since they can't be converted to string
        val initialValue: Any? = when (preference) {
            is StoragePickerPreference -> PreferenceManager.getDefaultSharedPreferences(preference.context).getStringSet(preference.key, null)
            is MasterSwitchPreference -> PreferenceManager.getDefaultSharedPreferences(preference.context).getBoolean(preference.key, false)
            else -> PreferenceManager.getDefaultSharedPreferences(preference.context).getString(preference.key, null)
        }
        sBindPreferenceSummaryToValueListener.onPreferenceChange(preference, initialValue)
    }

    fun setupStoragePickerPreference(storagePreference: StoragePickerPreference) {
        if (storagePreference.selectionType == StoragePickerPreference.SelectionType.FILE) {
            setupFilePickerPreference(storagePreference)
        } else {
            setupDirectoryPickerPreference(storagePreference)
        }
    }

    private fun setupDirectoryPickerPreference(storagePreference: StoragePickerPreference) {
        bindPreferenceSummaryToValue(storagePreference)
        val filePickerLauncher = fragment.registerForActivityResult(DirectoryPickerContract(storagePreference.permissions), ActivityResultCallback {
            if (it == null) {
                return@ActivityResultCallback
            }

            // Validate directory access before update preference
            if (directoryAccessValidator.getDirectoryAccessForPermission(it, storagePreference.permissions) == DirectoryAccessValidator.DirectoryAccessResult.OK) {
                if (storagePreference.persistPermissions) {
                    uriPermissionManager.persistDirectoryPermissions(it, storagePreference.permissions)
                }
                storagePreference.onDirectoryPicked(it)
            } else {
                showInvalidDirectoryAccessDialog()
            }
        })
        storagePreference.setOnPreferenceClickListener {
            val selectedUris = storagePreference.selectedUris
            if (storagePreference.multiSelection && selectedUris.isNotEmpty()) {
                showDirectoryListDialog(storagePreference) { filePickerLauncher.launch(selectedUris.first().toUri()) }
            } else {
                filePickerLauncher.launch(selectedUris.firstOrNull()?.toUri())
            }
            true
        }
    }

    /**
     * Shows the selected directories, allowing the user to add more or to remove them.
     */
    private fun showDirectoryListDialog(storagePreference: StoragePickerPreference, onAddDirectory: () -> Unit) {
        val context = fragment.requireContext()
        val directories = storagePreference.selectedUris.sorted()
        val directoryNames = directories.map { FileUtils.getAbsolutePathFromSAFUri(context, it.toUri()) ?: it }

        AlertDialog.Builder(context)
            .setTitle(R.string.rom_search_directories_title)
            .setItems(directoryNames.toTypedArray()) { _, which ->
                AlertDialog.Builder(context)
                    .setTitle(R.string.rom_search_directories_remove_title)
                    .setMessage(context.getString(R.string.rom_search_directories_remove_message, directoryNames[which]))
                    .setPositiveButton(R.string.remove) { _, _ -> storagePreference.removeSelectedUri(directories[which]) }
                    .setNegativeButton(R.string.cancel, null)
                    .show()
            }
            .setPositiveButton(R.string.rom_search_directories_add) { _, _ -> onAddDirectory() }
            .setNegativeButton(R.string.close, null)
            .show()
    }

    private fun setupFilePickerPreference(storagePreference: StoragePickerPreference) {
        bindPreferenceSummaryToValue(storagePreference)
        val filePickerLauncher = fragment.registerForActivityResult(FilePickerContract(storagePreference.permissions), storagePreference::onDirectoryPicked)
        storagePreference.setOnPreferenceClickListener { preference ->
            val initialUri = preference.getPersistedStringSet(null)?.firstOrNull()?.toUri()
            filePickerLauncher.launch(Pair(initialUri, storagePreference.mimeTypes?.toTypedArray()))
            true
        }
        if (storagePreference.persistPermissions) {
            storagePreference.addOnPreferenceChangeListener { _, newValue ->
                (newValue as? Set<String>)?.firstOrNull()?.let {
                    uriPermissionManager.persistFilePermissions(it.toUri(), storagePreference.permissions)
                }
                true
            }
        }
    }

    private fun showInvalidDirectoryAccessDialog() {
        AlertDialog.Builder(fragment.requireContext())
            .setTitle(R.string.error_invalid_directory)
            .setMessage(R.string.error_invalid_directory_description)
            .setPositiveButton(R.string.ok, null)
            .setCancelable(true)
            .show()
    }
}