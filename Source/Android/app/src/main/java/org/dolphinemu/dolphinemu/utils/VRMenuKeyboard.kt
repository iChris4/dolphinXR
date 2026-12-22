// SPDX-License-Identifier: GPL-2.0-or-later

package org.dolphinemu.dolphinemu.utils

import android.app.Activity
import android.content.Context
import android.text.InputType
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import androidx.core.widget.doAfterTextChanged
import org.dolphinemu.dolphinemu.NativeLibrary

/**
 * Text entry for the VR menus. A focused text field asks for the keyboard, which Quest shows as its
 * keyboard overlay over the immersive session (manifest feature oculus.software.overlay_keyboard).
 * The field itself is invisible; the VR menu shows the text, which goes back to native code after
 * each edit. Enter closes the keyboard.
 */
class VRMenuKeyboard(private val activity: Activity, private val parent: ViewGroup) {
    // Created on first use.
    private var textField: EditText? = null

    val isInUse: Boolean
        get() = textField?.hasFocus() == true

    private val inputMethodManager
        get() = activity.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager

    fun show(text: String) {
        activity.runOnUiThread {
            val field = textField ?: createTextField().also { textField = it }
            field.setText(text)
            field.setSelection(field.length())
            field.requestFocus()
            // After the layout pass that attaches a new field.
            field.post {
                if (!inputMethodManager.showSoftInput(field, 0))
                    Log.warning("[VRMenuKeyboard] The VR menu keyboard could not be shown")
            }
        }
    }

    private fun createTextField(): EditText {
        val field = EditText(activity).apply {
            alpha = 0f
            isSingleLine = true
            inputType = InputType.TYPE_CLASS_TEXT
            imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_EXTRACT_UI
            doAfterTextChanged { NativeLibrary.SetVRMenuText(it?.toString() ?: "", false) }
            setOnEditorActionListener { view, actionId, _ ->
                if (actionId != EditorInfo.IME_ACTION_DONE)
                    return@setOnEditorActionListener false
                NativeLibrary.SetVRMenuText(view.text.toString(), true)
                inputMethodManager.hideSoftInputFromWindow(view.windowToken, 0)
                view.clearFocus()
                true
            }
        }
        parent.addView(field, ViewGroup.LayoutParams(1, 1))
        return field
    }
}
