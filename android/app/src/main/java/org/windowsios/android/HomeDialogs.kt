package org.windowsios.android

import android.content.Context
import android.content.DialogInterface
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.runtime.remember
import androidx.compose.ui.state.ToggleableState
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import top.yukonga.miuix.kmp.basic.BasicComponent
import top.yukonga.miuix.kmp.basic.ButtonDefaults
import top.yukonga.miuix.kmp.basic.Checkbox
import top.yukonga.miuix.kmp.basic.RadioButton
import top.yukonga.miuix.kmp.basic.Text
import top.yukonga.miuix.kmp.basic.TextButton
import top.yukonga.miuix.kmp.basic.TextField
import top.yukonga.miuix.kmp.overlay.OverlayDialog
import top.yukonga.miuix.kmp.theme.MiuixTheme

fun interface HomeDialogValidation {
    fun confirm(dialog: HomeDialogModel, which: Int): Boolean
}

class HomeDialogModel(private val home: HomeUiState) : DialogInterface {
    var title: String? = null
    var message: String? = null
    var options: List<String> = emptyList()
    var selectedIndex by mutableStateOf(-1)
    var checked by mutableStateOf<List<Boolean>?>(null)
    var inputLabel: String? = null
    var input by mutableStateOf("")
    var error by mutableStateOf<String?>(null)
    var onItem: DialogInterface.OnClickListener? = null
    var onChecked: DialogInterface.OnMultiChoiceClickListener? = null
    val buttons = linkedMapOf<Int, Pair<String, HomeDialogValidation>>()

    override fun dismiss() {
        if (home.dialog === this) home.dialog = null
    }

    override fun cancel() = dismiss()

    fun choose(index: Int) {
        require(index in options.indices)
        val checks = checked
        if (checks != null) {
            error = null
            val enabled = !checks[index]
            checked = checks.mapIndexed { position, value -> if (position == index) enabled else value }
            onChecked?.onClick(this, index, enabled)
        } else if (onItem != null) {
            dismiss()
            onItem?.onClick(this, index)
        } else {
            selectedIndex = index
        }
    }

    fun press(which: Int) {
        if (home.dialog !== this) return
        val button = buttons[which] ?: return
        if (button.second.confirm(this, which)) dismiss()
    }
}

class HomeDialogBuilder(private val context: Context, private val home: HomeUiState) {
    private val model = HomeDialogModel(home)

    fun setTitle(title: String) = apply { model.title = title }
    fun setTitle(title: Int) = setTitle(context.getString(title))
    fun setMessage(message: String) = apply { model.message = message }
    fun setMessage(message: Int) = setMessage(context.getString(message))

    fun setItems(items: Array<String>, listener: DialogInterface.OnClickListener) = apply {
        model.options = items.toList()
        model.onItem = listener
    }

    fun setSingleChoiceItems(items: Array<String>, selected: Int) = apply {
        require(selected in items.indices)
        model.options = items.toList()
        model.selectedIndex = selected
    }

    fun setMultiChoiceItems(items: Array<CharSequence>, checked: BooleanArray,
        listener: DialogInterface.OnMultiChoiceClickListener) = apply {
        require(items.size == checked.size)
        model.options = items.map { it.toString() }
        model.checked = checked.toList()
        model.onChecked = listener
    }

    fun setInput(label: String, initial: String) = apply {
        model.inputLabel = label
        model.input = initial
    }

    private fun button(which: Int, text: String, listener: DialogInterface.OnClickListener?) = apply {
        model.buttons[which] = text to HomeDialogValidation { dialog, selected ->
            dialog.dismiss()
            listener?.onClick(dialog, selected)
            true
        }
    }

    fun setPositiveButton(text: String, listener: DialogInterface.OnClickListener?) =
        button(DialogInterface.BUTTON_POSITIVE, text, listener)
    fun setPositiveButton(text: Int, listener: DialogInterface.OnClickListener?) =
        setPositiveButton(context.getString(text), listener)
    fun setNegativeButton(text: Int, listener: DialogInterface.OnClickListener?) =
        button(DialogInterface.BUTTON_NEGATIVE, context.getString(text), listener)
    fun setNeutralButton(text: String, listener: DialogInterface.OnClickListener?) =
        button(DialogInterface.BUTTON_NEUTRAL, text, listener)
    fun setNeutralButton(text: Int, listener: DialogInterface.OnClickListener?) =
        setNeutralButton(context.getString(text), listener)

    fun setValidatedPositiveButton(text: String, listener: HomeDialogValidation) = apply {
        model.buttons[DialogInterface.BUTTON_POSITIVE] = text to listener
    }
    fun setValidatedPositiveButton(text: Int, listener: HomeDialogValidation) =
        setValidatedPositiveButton(context.getString(text), listener)

    fun show(): HomeDialogModel {
        home.dialog = model
        return model
    }
}

@Composable
fun HomeDialogs(home: HomeUiState) {
    val dialog = home.dialog ?: return
    key(dialog) {
        val focus = remember { FocusRequester() }
        OverlayDialog(show = true, title = dialog.title, onDismissRequest = dialog::cancel) {
            Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
                Column(Modifier.fillMaxWidth().heightIn(max = 340.dp).verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    dialog.message?.let { message ->
                        SelectionContainer {
                            Text(message, color = MiuixTheme.colorScheme.onSurfaceVariantSummary,
                                fontSize = 14.sp, lineHeight = 22.sp)
                        }
                    }
                    dialog.options.forEachIndexed { index, label ->
                        BasicComponent(title = label, onClick = { dialog.choose(index) },
                            insideMargin = PaddingValues(horizontal = 4.dp, vertical = 14.dp),
                            endActions = {
                                val checks = dialog.checked
                                if (checks != null) {
                                    Checkbox(state = if (checks[index]) ToggleableState.On else ToggleableState.Off,
                                        onClick = null)
                                } else if (dialog.onItem == null) {
                                    RadioButton(selected = dialog.selectedIndex == index, onClick = null)
                                }
                            })
                    }
                    dialog.inputLabel?.let { label ->
                        TextField(value = dialog.input, onValueChange = { dialog.input = it; dialog.error = null },
                            label = label, singleLine = true, modifier = Modifier.fillMaxWidth().focusRequester(focus),
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number))
                        LaunchedEffect(dialog) { focus.requestFocus() }
                    }
                }
                dialog.error?.let { Text(it, color = MiuixTheme.colorScheme.error, fontSize = 13.sp) }
                dialog.buttons[DialogInterface.BUTTON_NEUTRAL]?.let { (text, _) ->
                    TextButton(text = text, onClick = { dialog.press(DialogInterface.BUTTON_NEUTRAL) },
                        modifier = Modifier.fillMaxWidth())
                }
                Row(Modifier.fillMaxWidth().padding(top = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    listOf(DialogInterface.BUTTON_NEGATIVE, DialogInterface.BUTTON_POSITIVE).forEach { which ->
                        dialog.buttons[which]?.let { (text, _) ->
                            TextButton(text = text, onClick = { dialog.press(which) }, modifier = Modifier.weight(1f),
                                colors = if (which == DialogInterface.BUTTON_POSITIVE)
                                    ButtonDefaults.textButtonColorsPrimary() else ButtonDefaults.textButtonColors())
                        }
                    }
                }
            }
        }
    }
}
