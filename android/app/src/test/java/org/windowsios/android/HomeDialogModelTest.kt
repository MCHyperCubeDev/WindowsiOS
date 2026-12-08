package org.windowsios.android

import android.content.DialogInterface
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class HomeDialogModelTest {
    @Test
    fun validationKeepsInvalidInputOpen() {
        val home = HomeUiState()
        val dialog = HomeDialogModel(home)
        home.dialog = dialog
        dialog.input = "0"
        dialog.buttons[DialogInterface.BUTTON_POSITIVE] = "创建" to HomeDialogValidation { current, _ ->
            try {
                DiskImages.bytesForGiB(current.input)
                true
            } catch (invalid: IllegalArgumentException) {
                current.error = invalid.message
                false
            }
        }
        dialog.press(DialogInterface.BUTTON_POSITIVE)
        assertSame(dialog, home.dialog)
        assertFalse(dialog.error.isNullOrEmpty())
        dialog.input = "64"
        dialog.press(DialogInterface.BUTTON_POSITIVE)
        assertNull(home.dialog)
    }

    @Test
    fun nestedConfirmationSurvivesOldDialogDismissal() {
        val home = HomeUiState()
        val original = HomeDialogModel(home)
        val confirmation = HomeDialogModel(home)
        home.dialog = original
        original.buttons[DialogInterface.BUTTON_POSITIVE] = "保存" to HomeDialogValidation { _, _ ->
            home.dialog = confirmation
            true
        }
        original.press(DialogInterface.BUTTON_POSITIVE)
        assertSame(confirmation, home.dialog)
        confirmation.cancel()
        assertNull(home.dialog)
    }

    @Test
    fun choicesKeepSelectionAndForwardCheckboxChanges() {
        val home = HomeUiState()
        val dialog = HomeDialogModel(home)
        home.dialog = dialog
        dialog.options = listOf("CPU 0", "CPU 1")
        dialog.choose(1)
        assertEquals(1, dialog.selectedIndex)
        dialog.checked = listOf(false, false)
        var toggled = false
        dialog.onChecked = DialogInterface.OnMultiChoiceClickListener { _, index, checked ->
            assertEquals(0, index)
            toggled = checked
        }
        dialog.choose(0)
        assertTrue(dialog.checked!![0])
        assertTrue(toggled)
        dialog.choose(0)
        assertFalse(dialog.checked!![0])
        assertFalse(toggled)
    }

    @Test
    fun listSelectionClosesBeforeOpeningNextDialog() {
        val home = HomeUiState()
        val original = HomeDialogModel(home)
        val next = HomeDialogModel(home)
        original.options = listOf("windows.img")
        home.dialog = original
        original.onItem = DialogInterface.OnClickListener { _, index ->
            assertEquals(0, index)
            assertNull(home.dialog)
            home.dialog = next
        }
        original.choose(0)
        assertSame(next, home.dialog)
        original.dismiss()
        assertSame(next, home.dialog)
    }
}
