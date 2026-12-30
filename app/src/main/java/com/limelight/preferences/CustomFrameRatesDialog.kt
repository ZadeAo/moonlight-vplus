package com.limelight.preferences

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ViewGroup
import android.view.WindowManager
import androidx.activity.ComponentDialog
import androidx.compose.animation.animateColorAsState
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.waitForUpOrCancellation
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsFocusedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.Icon
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.input.InputMode
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalInputModeManager
import androidx.compose.ui.platform.ViewCompositionStrategy
import androidx.compose.ui.res.colorResource
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.view.WindowCompat
import com.limelight.R
import com.limelight.binding.input.MenuAxisNavigationState
import com.limelight.ui.isGamepadNavigationSource
import com.limelight.ui.theme.AppShapes
import com.limelight.utils.appAccentColor
import com.limelight.utils.appAccentSoftColor

/**
 * 常用帧率弹窗:列出全部候选帧率,每项一个开关,打开即加入游戏菜单的常用帧率。
 * 窗口外壳与 [CustomResolutionsDialog] 一致,但没有输入框与预设。
 */
object CustomFrameRatesDialog {

    /**
     * @param frameRates 固定候选帧率(不含自定义项)
     * @param customFrameRates 用户自定义帧率(会并入候选并持久化)
     * @param initialSelected 进入时已加入常用的帧率
     * @param onCommit 点击保存时回调最终的常用集合;取消不会调用
     * @param onCommitCustom 点击保存时回调最终的自定义帧率集合;取消不会调用
     */
    fun show(
        context: Context,
        frameRates: List<String>,
        customFrameRates: List<String>,
        initialSelected: Set<String>,
        onCommit: (Set<String>) -> Unit,
        onCommitCustom: (List<String>) -> Unit,
        onClosed: () -> Unit,
        requestInitialFocus: Boolean = false
    ): Dialog {
        val dialog = ComponentDialog(context, R.style.AppComposeDialogStyle)
        var confirmedByUser = false
        var current = initialSelected
        var currentCustom = customFrameRates
        val controllerFocusRequest = mutableIntStateOf(0)
        val touchNavigationActive = mutableStateOf(!requestInitialFocus)
        val axisNavigation = MenuAxisNavigationState()
        val composeView = ComposeView(context).apply {
            isFocusable = false
            isFocusableInTouchMode = false
            descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS
            setViewCompositionStrategy(ViewCompositionStrategy.DisposeOnDetachedFromWindow)
            setContent {
                CustomFrameRatesDialogContent(
                    frameRates = frameRates,
                    customFrameRates = customFrameRates,
                    initialSelected = initialSelected,
                    controllerFocusRequest = controllerFocusRequest.intValue,
                    onTouchNavigation = { touchNavigationActive.value = true },
                    onChanged = { current = it },
                    onCustomChanged = { currentCustom = it },
                    onCancel = { dialog.cancel() },
                    onConfirm = {
                        confirmedByUser = true
                        dialog.dismiss()
                    }
                )
            }
        }
        dialog.setContentView(
            composeView,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
        )
        dialog.setCanceledOnTouchOutside(false)
        val dialogController = object : CustomDialogController {
            override fun dispatchAxes(event: MotionEvent): Boolean {
                if (event.source and InputDevice.SOURCE_CLASS_JOYSTICK == 0) return false
                val transition = axisNavigation.update(CustomResolutionsDialog.defaultDialogAxisPairs(event))
                if (transition.changed && transition.pressedKeyCode != null &&
                    touchNavigationActive.value
                ) {
                    touchNavigationActive.value = false
                    controllerFocusRequest.intValue++
                }
                return false
            }
        }
        activeCustomDialogController = dialogController
        dialog.window?.decorView?.setOnGenericMotionListener { _, event ->
            dialogController.dispatchAxes(event)
        }
        dialog.setOnKeyListener { _, keyCode, event ->
            if (event.isGamepadNavigationSource() && event.action == KeyEvent.ACTION_DOWN &&
                touchNavigationActive.value
            ) {
                touchNavigationActive.value = false
                controllerFocusRequest.intValue++
            }
            com.limelight.ui.UiDismissKeyHandler.handle(
                event.action,
                keyCode,
                onDismiss = { dialog.cancel() },
                dismissOnBack = false
            )
        }
        dialog.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            WindowCompat.setDecorFitsSystemWindows(this, false)
            val hostWindow = (context as? Activity)?.window
            if (hostWindow != null) {
                decorView.systemUiVisibility = hostWindow.decorView.systemUiVisibility
                if (hostWindow.attributes.flags and WindowManager.LayoutParams.FLAG_FULLSCREEN != 0) {
                    addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN)
                }
            }
        }
        dialog.setOnDismissListener {
            if (activeCustomDialogController === dialogController) {
                activeCustomDialogController = null
            }
            // 取消、返回或宿主销毁导致的 dismiss 都不保存
            if (confirmedByUser) {
                // 先持久化自定义列表，onCommit 才能按最终候选列表判断是否全选
                onCommitCustom(currentCustom)
                onCommit(current)
            }
            onClosed()
        }
        dialog.show()
        CustomResolutionsDialog.applyDialogWidth(dialog, context)
        composeView.post {
            if (dialog.isShowing && requestInitialFocus && !touchNavigationActive.value) {
                controllerFocusRequest.intValue++
            }
        }
        return dialog
    }
}

@Composable
private fun CustomFrameRatesDialogContent(
    frameRates: List<String>,
    customFrameRates: List<String>,
    initialSelected: Set<String>,
    controllerFocusRequest: Int,
    onTouchNavigation: () -> Unit,
    onChanged: (Set<String>) -> Unit,
    onCustomChanged: (List<String>) -> Unit,
    onCancel: () -> Unit,
    onConfirm: () -> Unit
) {
    var selected by remember { mutableStateOf(initialSelected) }
    var customRates by remember { mutableStateOf(customFrameRates) }
    var fpsText by remember { mutableStateOf("") }
    var inputErrorRes by remember { mutableStateOf<Int?>(null) }
    val allFrameRates = remember(frameRates, customRates) {
        (frameRates + customRates)
            .mapNotNull { it.toIntOrNull()?.takeIf { fps -> fps > 0 }?.toString() }
            .distinct()
            .sortedBy { it.toInt() }
    }
    val customSet = customRates.toSet()

    fun submitCustomFrameRate() {
        val value = fpsText.trim().toIntOrNull()
        val error = when {
            value == null -> R.string.custom_frame_rate_error_invalid
            value !in 1..1000 -> R.string.custom_frame_rate_error_range
            value.toString() in allFrameRates -> R.string.custom_frame_rate_error_duplicate
            else -> null
        }
        inputErrorRes = error
        if (error != null || value == null) return
        val fps = value.toString()
        val nextCustom = (customRates + fps).distinct().sortedBy { it.toInt() }
        val nextSelected = selected + fps
        customRates = nextCustom
        selected = nextSelected
        fpsText = ""
        onCustomChanged(nextCustom)
        onChanged(nextSelected)
    }

    fun deleteCustomFrameRate(fps: String) {
        val nextCustom = customRates - fps
        val nextSelected = selected - fps
        customRates = nextCustom
        selected = nextSelected
        inputErrorRes = null
        onCustomChanged(nextCustom)
        onChanged(nextSelected)
    }

    var handledControllerFocusRequest by remember { mutableIntStateOf(0) }
    val firstRowFocus = remember { FocusRequester() }
    var firstRowPlaced by remember { mutableStateOf(false) }
    val inputModeManager = LocalInputModeManager.current
    LaunchedEffect(controllerFocusRequest, firstRowPlaced) {
        if (!firstRowPlaced || controllerFocusRequest <= handledControllerFocusRequest) return@LaunchedEffect
        inputModeManager.requestInputMode(InputMode.Keyboard)
        runCatching { firstRowFocus.requestFocus() }
        handledControllerFocusRequest = controllerFocusRequest
    }

    val configuration = LocalConfiguration.current
    val surfaceShape = AppShapes.overlay
    val gradient = Brush.linearGradient(
        listOf(
            colorResource(R.color.app_dialog_surface_gradient_start),
            colorResource(R.color.app_dialog_surface_gradient_center),
            colorResource(R.color.app_dialog_surface_gradient_end)
        )
    )
    val maxSurfaceHeight = (configuration.screenHeightDp * 0.86f).dp

    Box(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(max = maxSurfaceHeight)
            .wrapContentHeight(unbounded = true)
            .clip(surfaceShape)
            .background(gradient)
            .border(1.dp, colorResource(R.color.app_dialog_outline), surfaceShape)
            .pointerInput(Unit) {
                awaitEachGesture {
                    awaitFirstDown(requireUnconsumed = false)
                    onTouchNavigation()
                    waitForUpOrCancellation()
                }
            }
            .padding(14.dp)
    ) {
        Column(
            modifier = Modifier.heightIn(max = maxSurfaceHeight - 28.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(9.dp)
            ) {
                Box(
                    modifier = Modifier
                        .size(34.dp)
                        .clip(AppShapes.medium)
                        .background(appAccentSoftColor()),
                    contentAlignment = Alignment.Center
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_resolution_cute),
                        contentDescription = null,
                        tint = appAccentColor(),
                        modifier = Modifier.size(20.dp)
                    )
                }
                Text(
                    text = stringResource(R.string.title_custom_frame_rates),
                    color = colorResource(R.color.app_dialog_text_primary),
                    fontSize = 17.sp,
                    fontWeight = FontWeight.Bold
                )
            }
            Text(
                text = stringResource(R.string.custom_frame_rate_hint),
                color = colorResource(R.color.app_dialog_text_secondary),
                fontSize = 12.sp,
                lineHeight = 17.sp
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                BasicTextField(
                    value = fpsText,
                    onValueChange = {
                        fpsText = it.filter(Char::isDigit).take(4)
                        inputErrorRes = null
                    },
                    singleLine = true,
                    textStyle = TextStyle(
                        color = colorResource(R.color.app_dialog_text_primary),
                        fontSize = 15.sp,
                        fontWeight = FontWeight.Bold
                    ),
                    cursorBrush = SolidColor(appAccentColor()),
                    keyboardOptions = KeyboardOptions(
                        keyboardType = KeyboardType.Number,
                        imeAction = ImeAction.Done
                    ),
                    keyboardActions = KeyboardActions(onDone = { submitCustomFrameRate() }),
                    modifier = Modifier.weight(1f),
                    decorationBox = { innerTextField ->
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .heightIn(min = 38.dp)
                                .clip(AppShapes.medium)
                                .background(colorResource(R.color.app_dialog_surface))
                                .border(
                                    1.dp,
                                    if (inputErrorRes != null) {
                                        colorResource(R.color.app_action_sheet_danger)
                                    } else {
                                        colorResource(R.color.app_dialog_outline)
                                    },
                                    AppShapes.medium
                                )
                                .padding(horizontal = 10.dp, vertical = 8.dp),
                            contentAlignment = Alignment.CenterStart
                        ) {
                            if (fpsText.isEmpty()) {
                                Text(
                                    text = stringResource(R.string.custom_frame_rate_input_hint),
                                    color = colorResource(R.color.app_dialog_text_disabled),
                                    fontSize = 13.5.sp
                                )
                            }
                            innerTextField()
                        }
                    }
                )
                Box(
                    modifier = Modifier
                        .clip(AppShapes.medium)
                        .background(appAccentSoftColor())
                        .handleGamepadConfirm(::submitCustomFrameRate)
                        .clickable(onClick = ::submitCustomFrameRate)
                        .padding(horizontal = 12.dp, vertical = 9.dp),
                    contentAlignment = Alignment.Center
                ) {
                    Text(
                        text = stringResource(R.string.custom_frame_rate_add),
                        color = appAccentColor(),
                        fontSize = 13.sp,
                        fontWeight = FontWeight.Bold
                    )
                }
            }
            inputErrorRes?.let { errorRes ->
                Text(
                    text = stringResource(errorRes),
                    color = colorResource(R.color.app_action_sheet_danger),
                    fontSize = 12.sp
                )
            }
            LazyColumn(
                modifier = Modifier.fillMaxWidth().weight(1f, fill = false),
                verticalArrangement = Arrangement.spacedBy(7.dp)
            ) {
                items(allFrameRates, key = { it }) { fps ->
                    val isFirst = fps == allFrameRates.first()
                    FrameRateRow(
                        fps = fps,
                        checked = fps in selected,
                        isCustom = fps in customSet,
                        modifier = if (isFirst) {
                            Modifier
                                .focusRequester(firstRowFocus)
                                .onGloballyPositioned { firstRowPlaced = true }
                        } else Modifier,
                        onToggle = {
                            val nextSelected =
                                if (fps in selected) selected - fps else selected + fps
                            selected = nextSelected
                            onChanged(nextSelected)
                        },
                        onDelete = if (fps in customSet) {
                            { deleteCustomFrameRate(fps) }
                        } else {
                            null
                        }
                    )
                }
            }
            FooterRow(onCancel = onCancel, onConfirm = onConfirm)
        }
    }
}

@Composable
private fun FrameRateRow(
    fps: String,
    checked: Boolean,
    isCustom: Boolean,
    modifier: Modifier,
    onToggle: () -> Unit,
    onDelete: (() -> Unit)? = null
) {
    val rowShape = AppShapes.medium
    val accent = appAccentColor()
    val interaction = remember { MutableInteractionSource() }
    val focused by interaction.collectIsFocusedAsState()
    val showFocus = focusIndicationVisible(focused)
    val bg by animateColorAsState(
        targetValue = if (showFocus) appAccentSoftColor() else colorResource(R.color.app_dialog_surface_elevated),
        label = "fpsRowBg"
    )
    val borderColor by animateColorAsState(
        targetValue = if (showFocus) accent else colorResource(R.color.app_dialog_outline),
        label = "fpsRowBorder"
    )
    val deleteAction = onDelete
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(rowShape)
            .background(bg)
            .border(if (showFocus) 1.5.dp else 1.dp, borderColor, rowShape)
            .padding(start = 11.dp, end = 9.dp, top = 6.dp, bottom = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp)
    ) {
        Row(
            modifier = modifier
                .weight(1f)
                .handleGamepadConfirm(onToggle)
                .clickable(
                    interactionSource = interaction,
                    indication = LocalIndication.current,
                    onClick = onToggle
                ),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = fps,
                    color = colorResource(R.color.app_dialog_text_primary),
                    fontSize = 15.5.sp,
                    fontWeight = FontWeight.Bold
                )
                Text(
                    text = stringResource(
                        if (isCustom) {
                            R.string.custom_frame_rate_custom_label
                        } else {
                            R.string.custom_frame_rate_add_favorite
                        }
                    ),
                    color = colorResource(R.color.app_dialog_text_secondary),
                    fontSize = 11.sp
                )
            }
            // 点击由整行处理,开关本身只显示状态
            Switch(
                checked = checked,
                onCheckedChange = null,
                colors = SwitchDefaults.colors(checkedTrackColor = accent)
            )
        }
        if (deleteAction != null) {
            Box(
                modifier = Modifier
                    .size(28.dp)
                    .clip(AppShapes.medium)
                    .background(colorResource(R.color.app_dialog_surface))
                    .handleGamepadConfirm(deleteAction)
                    .clickable(onClick = deleteAction),
                contentAlignment = Alignment.Center
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_delete),
                    contentDescription = stringResource(R.string.custom_frame_rate_delete_contentdesc, fps),
                    tint = colorResource(R.color.app_action_sheet_danger),
                    modifier = Modifier.size(15.dp)
                )
            }
        }
    }
}
