package com.pes2017.recomp

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.util.AttributeSet
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * The on-screen pad: what it looks like, what a finger on it means, and the
 * editor that lets the player move it about.
 *
 * Two jobs in one view because they are the same geometry seen twice. In
 * play it reads fingers and pushes a controller state at the runtime; in
 * edit it reads fingers and moves the controls themselves. Nothing here
 * talks to the guest directly -- it all goes through NativeBridge, which is
 * the only thing the runtime sees.
 */
class TouchOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    private val prefs by lazy { Prefs(context) }

    var layout: ControlLayout = ControlLayout.defaults()
        set(value) {
            field = value
            releaseEverything()
            invalidate()
        }

    /** Told when the selection changes so the editor's panel can follow. */
    var onSelectionChanged: ((ControlElement?) -> Unit)? = null

    /** Told when a control was moved or resized, so the layout can be saved. */
    var onLayoutEdited: (() -> Unit)? = null

    var editing: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            releaseEverything()
            selected = if (value) selected else null
            invalidate()
        }

    var selected: ControlElement? = null
        private set

    /** PlayStation names and symbols (Cross, Circle, L1, OPTIONS) instead of Xbox ones (A, B, LB, START). */
    var playStation: Boolean = true
        set(value) {
            if (field == value) return
            field = value
            invalidate()
        }

    /** Snapping makes a tidy row possible with a thumb; the editor offers it. */
    var snapToGrid: Boolean = false

    private val density = resources.displayMetrics.density

    // ---- what is being touched right now ----------------------------------
    // A pointer is claimed by one control for as long as it is down, so a
    // thumb that slides off the fire button keeps firing -- which is what
    // every phone shooter does, and what a player expects.
    private val claims = HashMap<Int, ControlElement>()
    private val stickPositions = HashMap<String, FloatArray>()   // id -> normalised x, y
    private val held = HashSet<String>()
    private val toggled = HashSet<String>()
    private var lookPointer = -1
    private var lookLastX = 0f
    private var lookLastY = 0f

    // Drag gestures on buttons: where each finger landed and the direction it
    // has gone. Only used when DragBindings has something bound.
    private val dragOrigin = HashMap<Int, FloatArray>()
    private val dragDirection = HashMap<Int, DragDirection>()

    // Auto-run: the move stick held at its rim presses sprint for the player.
    private var autoRun = false
    var autoRunEnabled: Boolean = true

    /** Attack or defence, for the face buttons' names. UNKNOWN shows both until something feeds it. */
    var possession: Possession = Possession.ATTACK
        set(value) {
            if (field == value) return
            field = value
            invalidate()
        }

    // The d-pad is one cross under one finger: id -> the bit it holds now.
    // A second finger on the cross is ignored, and a bit that was let go
    // stays down for a moment so a tap shorter than a frame is still seen.
    private var dpadPointer = -1
    private val dpadBits = HashMap<String, Int>()
    private var dpadClear: Runnable? = null

    // A macro is playing: the fingers are not heard. A state push that
    // happens during the run is remembered and sent once it ends, so a bit
    // let go mid-run cannot stay down. Nothing is sent during the run.
    private var pendingPush = false
    private var macroFlushScheduled = false
    private val macroFlush = object : Runnable {
        override fun run() {
            if (Macro.playing) {
                postDelayed(this, MACRO_FLUSH_MS)
                return
            }
            macroFlushScheduled = false
            if (pendingPush) {
                pushState()
                invalidate()
            }
        }
    }

    // ---- editing -----------------------------------------------------------
    private var dragPointer = -1
    private var dragElement: ControlElement? = null
    private var dragOffsetX = 0f
    private var dragOffsetY = 0f
    private var dragMoved = false
    private var pinchStartDistance = 0f
    private var pinchStartSize = 0f
    private var pinching = false

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
    }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        isFakeBoldText = true
    }
    private val subText = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        isFakeBoldText = true
    }
    private val highlightPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
    }
    private val notchPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
    }
    private val dimplePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val dashed = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
        pathEffect = DashPathEffect(floatArrayOf(10f * density, 8f * density), 0f)
    }
    private val path = Path()
    private val box = RectF()
    private val tempRect = RectF()

    init {
        isFocusable = false
        isClickable = false
        setWillNotDraw(false)
    }

    // ---- geometry ----------------------------------------------------------

    private fun centreX(element: ControlElement) = element.xFrac * width
    private fun centreY(element: ControlElement) = element.yFrac * height
    private fun radius(element: ControlElement) = element.sizeDp * density * 0.5f

    /** The look area is a rectangle; everything else is a circle. */
    private fun rectOf(element: ControlElement, into: RectF) {
        val halfWidth = element.sizeDp * density * 0.5f
        val halfHeight = halfWidth * 0.62f
        into.set(
            centreX(element) - halfWidth, centreY(element) - halfHeight,
            centreX(element) + halfWidth, centreY(element) + halfHeight,
        )
    }

    private fun hit(element: ControlElement, x: Float, y: Float): Boolean {
        if (element.kind == ControlKind.LOOK) {
            rectOf(element, box)
            return box.contains(x, y)
        }
        // A touch a little outside still counts: glass has no edges to feel,
        // and a button that needs to be hit exactly is a button that gets
        // missed in a firefight.
        val slack = TOUCH_SLACK_DP * density
        return hypot(x - centreX(element), y - centreY(element)) <= radius(element) + slack
    }

    /**
     * The control nearest the finger, measured as the share of its touch
     * radius the finger sits at, so a small button inside a big one's slack
     * still wins. Buttons first, the look area last: it sits under everything.
     */
    private fun elementAt(x: Float, y: Float, includeHidden: Boolean = false): ControlElement? {
        var best: ControlElement? = null
        var bestReach = Float.MAX_VALUE
        for (element in layout.elements) {
            if (element.kind == ControlKind.LOOK) continue
            if (!element.visible && !includeHidden) continue
            val reach = touchShare(element, x, y) ?: continue
            if (reach < bestReach) {
                bestReach = reach
                best = element
            }
        }
        if (best != null) return best
        for (element in layout.elements) {
            if (element.kind != ControlKind.LOOK) continue
            if (!element.visible && !includeHidden) continue
            if (hit(element, x, y)) return element
        }
        return null
    }

    /** How far into a control's touch reach a finger is (0 at its middle), or null when it misses. */
    private fun touchShare(element: ControlElement, x: Float, y: Float): Float? {
        val reach = radius(element) + TOUCH_SLACK_DP * density
        val distance = hypot(x - centreX(element), y - centreY(element))
        if (distance > reach) return null
        return distance / reach
    }

    // ---- the state the guest sees -------------------------------------------

    private fun pushState() {
        var buttons = 0
        var leftTrigger = 0
        var rightTrigger = 0
        var leftX = 0f
        var leftY = 0f
        var rightX = 0f
        var rightY = 0f

        for (element in layout.elements) {
            if (!element.visible) continue
            val on = held.contains(element.id) || toggled.contains(element.id)
            when (element.kind) {
                ControlKind.BUTTON -> if (on) buttons = buttons or element.value
                ControlKind.TRIGGER -> if (on) {
                    if (element.value == 0) leftTrigger = 255 else rightTrigger = 255
                }
                ControlKind.STICK -> {
                    val position = stickPositions[element.id]
                    if (position != null) {
                        if (element.value == 0) {
                            leftX += position[0]
                            leftY += position[1]
                        } else {
                            rightX += position[0]
                            rightY += position[1]
                        }
                    }
                }
                ControlKind.LOOK -> Unit   // sent as deltas, not as a stick
                ControlKind.DPAD -> buttons = buttons or (dpadBits[element.id] ?: 0)
            }
        }
        // Auto-run: the stick at its rim holds the dash button.
        if (autoRun) buttons = buttons or ButtonActions.AUTO_RUN.xinput
        // Drag gestures (nothing is bound yet, so this adds nothing: see DragBindings).
        for ((pointerId, direction) in dragDirection) {
            val element = claims[pointerId] ?: continue
            val effect = DragBindings.effects[element.id to direction] ?: continue
            buttons = buttons or effect.buttons
            leftX += effect.stickX
            leftY += effect.stickY
        }
        // A macro is playing: the fingers are not heard, so a run repeats
        // exactly. Remember the push instead: once the run ends it is sent,
        // or a bit let go mid-run would stay down forever.
        if (Macro.playing) {
            pendingPush = true
            scheduleMacroFlush()
            return
        }
        pendingPush = false
        val lx = leftX.coerceIn(-1f, 1f); val ly = leftY.coerceIn(-1f, 1f)
        val rx = rightX.coerceIn(-1f, 1f); val ry = rightY.coerceIn(-1f, 1f)
        Macro.record(Macro.TOUCH, buttons, leftTrigger, rightTrigger, lx, ly, rx, ry)
        NativeBridge.nativeTouchState(buttons, leftTrigger, rightTrigger, lx, ly, rx, ry)
    }

    /**
     * Waits for the macro to stop, then sends the state that moved during it.
     * Nothing is sent while [Macro.playing] is true, so a run keeps repeating
     * exactly; the overlay's state goes out once the run is over.
     */
    private fun scheduleMacroFlush() {
        if (macroFlushScheduled) return
        macroFlushScheduled = true
        postDelayed(macroFlush, MACRO_FLUSH_MS)
    }

    /** Everything up: called when the pad is hidden, edited, or paused. */
    fun releaseEverything() {
        claims.clear()
        stickPositions.clear()
        held.clear()
        autoRun = false
        dragOrigin.clear()
        dragDirection.clear()
        // A d-pad bit is let go at once here: nothing may stay down after a
        // pause, the editor opening, or a cancelled gesture.
        clearDpad()
        // Toggles survive a pause -- a player who was aiming down sights
        // before the phone rang is still aiming when they come back -- but
        // not the editor, which would otherwise leave a bit stuck down.
        if (editing) toggled.clear()
        lookPointer = -1
        if (NativeBridge.isLoaded()) {
            NativeBridge.nativeLookEnd()
            pushState()
        }
        invalidate()
    }

    // ---- touches --------------------------------------------------------------

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (editing) return editTouch(event)
        return playTouch(event)
    }

    private fun playTouch(event: MotionEvent): Boolean {
        var changed = false
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val index = event.actionIndex
                val x = event.getX(index)
                val y = event.getY(index)
                if (modeToggleBounds().contains(x, y)) {
                    triggerHaptic()
                    possession = if (possession == Possession.DEFENSE) {
                        Possession.ATTACK
                    } else {
                        Possession.DEFENSE
                    }
                    changed = true
                } else {
                    changed = press(event.getPointerId(index), x, y)
                }
            }

            MotionEvent.ACTION_MOVE -> {
                for (index in 0 until event.pointerCount) {
                    val id = event.getPointerId(index)
                    val x = event.getX(index)
                    val y = event.getY(index)
                    if (id == lookPointer) {
                        // Every sample between frames matters for a smooth
                        // turn, so the batched history is used too.
                        for (h in 0 until event.historySize) {
                            sendLook(event.getHistoricalX(index, h), event.getHistoricalY(index, h))
                        }
                        sendLook(x, y)
                        continue
                    }
                    val element = claims[id] ?: continue
                    when (element.kind) {
                        ControlKind.STICK -> { moveStick(element, x, y); changed = true }
                        ControlKind.DPAD -> if (id == dpadPointer && moveDpad(element, x, y)) changed = true
                        ControlKind.BUTTON -> if (trackDrag(id, element, x, y)) changed = true
                        else -> Unit
                    }
                }
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val index = event.actionIndex
                changed = release(event.getPointerId(index))
            }

            MotionEvent.ACTION_CANCEL -> {
                releaseEverything()
                return true
            }
        }
        if (changed) {
            pushState()
            invalidate()
        }
        return true
    }

    private fun triggerHaptic() {
        if (!prefs.vibration) return
        try {
            performHapticFeedback(
                HapticFeedbackConstants.VIRTUAL_KEY,
                HapticFeedbackConstants.FLAG_IGNORE_GLOBAL_SETTING,
            )
        } catch (_: Throwable) {}
    }

    private fun press(pointerId: Int, x: Float, y: Float): Boolean {
        val element = elementAt(x, y) ?: return false
        if (element.kind == ControlKind.LOOK) {
            lookPointer = pointerId
            lookLastX = x
            lookLastY = y
            return false
        }
        // The cross belongs to the first finger on it: a thumb that lands
        // on it while another already points must not take the direction.
        if (element.kind == ControlKind.DPAD && dpadPointer != -1) return false
        triggerHaptic()
        claims[pointerId] = element
        if (element.kind == ControlKind.BUTTON) dragOrigin[pointerId] = floatArrayOf(x, y)
        when (element.kind) {
            ControlKind.STICK -> moveStick(element, x, y)
            ControlKind.BUTTON, ControlKind.TRIGGER -> {
                if (element.toggle) {
                    if (!toggled.remove(element.id)) toggled.add(element.id)
                } else {
                    held.add(element.id)
                }
            }
            ControlKind.DPAD -> {
                dpadPointer = pointerId
                cancelDpadClear()
                moveDpad(element, x, y)
            }
            ControlKind.LOOK -> Unit
        }
        return true
    }

    private fun release(pointerId: Int): Boolean {
        if (pointerId == lookPointer) {
            lookPointer = -1
            NativeBridge.nativeLookEnd()
            return false
        }
        val element = claims.remove(pointerId) ?: return false
        dragOrigin.remove(pointerId)
        dragDirection.remove(pointerId)
        when (element.kind) {
            ControlKind.STICK -> {
                stickPositions.remove(element.id)
                if (element.value == 0) autoRun = false
            }
            ControlKind.DPAD -> return releaseDpad(element)
            else -> held.remove(element.id)
        }
        return true
    }

    /**
     * The bit under the finger, or 0 with none: inside the cross it follows
     * the finger, and outside it the last direction is kept, so sliding off
     * the edge does not snap the player somewhere else.
     */
    private fun moveDpad(element: ControlElement, x: Float, y: Float): Boolean {
        val dx = x - centreX(element)
        val dy = y - centreY(element)
        if (hypot(dx, dy) > radius(element)) return false
        val bit = dpadBitFor(dx, dy, radius(element))
        if (bit == (dpadBits[element.id] ?: 0)) return false
        if (bit == 0) dpadBits.remove(element.id) else dpadBits[element.id] = bit
        return true
    }

    /**
     * Lets the d-pad go: the bit stays down for [DPAD_HOLD_MS] so the game,
     * which reads its pad once a frame, still sees a quick tap. Nothing is
     * held after a cancellation or a pause -- those call [clearDpad].
     */
    private fun releaseDpad(element: ControlElement): Boolean {
        dpadPointer = -1
        if (dpadBits[element.id] == null) return false
        cancelDpadClear()
        val clear = Runnable {
            dpadBits.remove(element.id)
            dpadClear = null
            if (NativeBridge.isLoaded()) pushState()
            invalidate()
        }
        dpadClear = clear
        postDelayed(clear, DPAD_HOLD_MS)
        return true
    }

    /** Drops every d-pad bit now, pending timed releases included. */
    private fun clearDpad() {
        cancelDpadClear()
        dpadBits.clear()
        dpadPointer = -1
    }

    private fun cancelDpadClear() {
        dpadClear?.let { removeCallbacks(it) }
        dpadClear = null
    }

    private fun sendLook(x: Float, y: Float) {
        val dx = x - lookLastX
        val dy = y - lookLastY
        lookLastX = x
        lookLastY = y
        if (dx != 0f || dy != 0f) NativeBridge.nativeLookDelta(dx, dy)
    }

    private fun moveStick(element: ControlElement, x: Float, y: Float) {
        val r = radius(element)
        var dx = (x - centreX(element)) / r
        // The guest's Y points up; the screen's points down.
        var dy = -(y - centreY(element)) / r
        val length = hypot(dx, dy)
        // The move stick (value 0) decides auto-run from how far the finger is,
        // measured before the clamp below.
        if (element.value == 0) updateAutoRun(length)
        if (length > 1f) { dx /= length; dy /= length }
        stickPositions[element.id] = floatArrayOf(dx, dy)
    }

    /** Hysteresis: in at the rim, out a little inside it, so a trembling thumb does not flicker. */
    private fun updateAutoRun(length: Float) {
        if (!autoRunEnabled) {
            autoRun = false
            return
        }
        autoRun = if (autoRun) length >= AUTORUN_EXIT else length >= AUTORUN_ENTER
    }

    /**
     * Follows a finger that landed on a button and records which way it has
     * gone. True when the direction changed and the state must be pushed.
     * Does nothing for a button with no drag bound.
     */
    private fun trackDrag(pointerId: Int, element: ControlElement, x: Float, y: Float): Boolean {
        if (DragBindings.effects.keys.none { it.first == element.id }) return false
        val origin = dragOrigin[pointerId] ?: return false
        val direction = DragBindings.classify(
            x - origin[0], y - origin[1], DragBindings.THRESHOLD_DP * density,
        )
        if (direction == (dragDirection[pointerId] ?: DragDirection.NONE)) return false
        if (direction == DragDirection.NONE) dragDirection.remove(pointerId)
        else dragDirection[pointerId] = direction
        return true
    }

    // ---- editing ----------------------------------------------------------------

    fun select(element: ControlElement?) {
        selected = element
        onSelectionChanged?.invoke(element)
        invalidate()
    }

    private fun editTouch(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = event.x
                val y = event.y
                // Hidden controls are still reachable in the editor: turning
                // one back on is impossible otherwise.
                val element = elementAt(x, y, includeHidden = true)
                if (element != null) {
                    select(element)
                    dragPointer = event.getPointerId(0)
                    dragElement = element
                    dragOffsetX = centreX(element) - x
                    dragOffsetY = centreY(element) - y
                    dragMoved = false
                } else {
                    select(null)
                    dragElement = null
                    dragPointer = -1
                }
            }

            MotionEvent.ACTION_POINTER_DOWN -> {
                // Two fingers on the selected control resize it; two thumbs
                // on two different controls are not a pinch, and must not
                // resize the one that happened to be selected.
                val element = dragElement ?: selected
                if (element != null && event.pointerCount == 2 && bothOn(element, event)) {
                    pinching = true
                    pinchStartDistance = max(1f, spread(event))
                    pinchStartSize = element.sizeDp
                }
            }

            MotionEvent.ACTION_MOVE -> {
                val element = dragElement ?: selected ?: return true
                if (pinching && event.pointerCount >= 2) {
                    val scale = spread(event) / pinchStartDistance
                    element.sizeDp = (pinchStartSize * scale)
                        .coerceIn(minimumSize(element), maximumSize(element))
                    dragMoved = true
                    onSelectionChanged?.invoke(element)
                    invalidate()
                    return true
                }
                val index = event.findPointerIndex(dragPointer)
                if (index < 0) return true
                var x = event.getX(index) + dragOffsetX
                var y = event.getY(index) + dragOffsetY
                if (snapToGrid) {
                    val step = 24f * density
                    x = (x / step).roundToInt() * step
                    y = (y / step).roundToInt() * step
                }
                // Kept on screen, with a margin so nothing hides under the
                // gesture bar or a punch-hole camera.
                val margin = 8f * density
                element.xFrac = (x.coerceIn(margin, width - margin)) / max(1, width)
                element.yFrac = (y.coerceIn(margin, height - margin)) / max(1, height)
                dragMoved = true
                invalidate()
            }

            MotionEvent.ACTION_POINTER_UP -> {
                if (event.pointerCount <= 2) pinching = false
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (dragMoved) {
                    // Dropped on (or grown into) a neighbour: step it aside.
                    (dragElement ?: selected)?.let { keepApart(it) }
                    onLayoutEdited?.invoke()
                }
                dragPointer = -1
                dragElement = null
                pinching = false
                dragMoved = false
            }
        }
        return true
    }

    /**
     * Moves [element] off any shown control it covers, so two controls never
     * share a touch: each pass pushes it straight away from the nearest overlap
     * until there is a small gap (more than the touch slack in [hit]), keeping it
     * on screen. A crowded spot can leave it touching after the last pass; that
     * is rare, and the player can still move it by hand.
     */
    fun keepApart(element: ControlElement) {
        if (width == 0 || height == 0 || element.kind == ControlKind.LOOK) return
        val gap = 14f * density
        val margin = 8f * density
        repeat(24) {
            var moved = false
            for (other in layout.elements) {
                if (other === element || !other.visible || other.kind == ControlKind.LOOK) continue
                val dx = centreX(element) - centreX(other)
                val dy = centreY(element) - centreY(other)
                val distance = hypot(dx, dy)
                val needed = radius(element) + radius(other) + gap
                if (distance >= needed) continue
                // Exactly on top: push towards the screen's middle, which has room.
                val ux = if (distance > 0.5f) dx / distance else if (centreX(element) > width / 2f) -1f else 1f
                val uy = if (distance > 0.5f) dy / distance else 0f
                val push = needed - distance
                val r = radius(element) + margin
                val x = (centreX(element) + ux * push).coerceIn(r, max(r, width - r))
                val y = (centreY(element) + uy * push).coerceIn(r, max(r, height - r))
                element.xFrac = x / width
                element.yFrac = y / height
                moved = true
            }
            if (!moved) {
                invalidate()
                return
            }
        }
        invalidate()
    }

    private fun minimumSize(element: ControlElement): Float = ControlLayout.sizeRange(element.kind).first

    private fun maximumSize(element: ControlElement): Float = ControlLayout.sizeRange(element.kind).second

    /** True when both fingers of [event] are on (or within the slack of) [element]. */
    private fun bothOn(element: ControlElement, event: MotionEvent): Boolean {
        if (event.pointerCount < 2) return false
        for (index in 0 until 2) {
            if (!hit(element, event.getX(index), event.getY(index))) return false
        }
        return true
    }

    private fun spread(event: MotionEvent): Float {
        if (event.pointerCount < 2) return 1f
        return hypot(event.getX(0) - event.getX(1), event.getY(0) - event.getY(1))
    }

    // ---- drawing ------------------------------------------------------------------

    override fun onDraw(canvas: Canvas) {
        for (element in layout.elements) {
            if (!element.visible && !editing) continue
            val faded = editing && !element.visible
            val alpha = if (editing) max(0.28f, element.alpha) else element.alpha
            when (element.kind) {
                ControlKind.LOOK -> drawLook(canvas, element, faded)
                ControlKind.STICK -> drawStick(canvas, element, alpha, faded)
                ControlKind.DPAD -> drawDpad(canvas, element, alpha, faded)
                ControlKind.BUTTON, ControlKind.TRIGGER -> drawButton(canvas, element, alpha, faded)
            }
            // The d-pad draws its own square ring around the cross.
            if (editing && element === selected && element.kind != ControlKind.DPAD) {
                drawSelection(canvas, element)
            }
        }
        if (!editing) drawModeToggle(canvas)
    }

    /** Fixed mode button, kept separate from the editable game controls. */
    private fun modeToggleBounds(): RectF {
        val buttonWidth = 132f * density
        val buttonHeight = 42f * density
        val centerX = width * 0.5f
        val centerY = 58f * density
        return RectF(
            centerX - buttonWidth * 0.5f,
            centerY - buttonHeight * 0.5f,
            centerX + buttonWidth * 0.5f,
            centerY + buttonHeight * 0.5f,
        )
    }

    private fun drawModeToggle(canvas: Canvas) {
        val bounds = modeToggleBounds()
        val defending = possession == Possession.DEFENSE
        val accent = if (defending) Color.rgb(225, 75, 75) else Color.rgb(45, 175, 110)

        fill.color = Color.argb(218, 15, 20, 28)
        canvas.drawRoundRect(bounds, 11f * density, 11f * density, fill)

        stroke.color = Color.argb(
            245, Color.red(accent), Color.green(accent), Color.blue(accent),
        )
        stroke.strokeWidth = 1.8f * density
        canvas.drawRoundRect(bounds, 11f * density, 11f * density, stroke)

        text.textSize = 12f * density
        text.color = Color.WHITE
        val current = if (defending) "DEFESA" else "ATAQUE"
        canvas.drawText(
            current,
            bounds.centerX(),
            bounds.centerY() - 2f * density,
            text,
        )

        subText.textSize = 7.5f * density
        subText.color = Color.argb(225, 220, 226, 235)
        val next = if (defending) "TOQUE PARA ATACAR" else "TOQUE PARA DEFENDER"
        canvas.drawText(
            next,
            bounds.centerX(),
            bounds.centerY() + 12f * density,
            subText,
        )
    }

    private fun shade(alpha: Float, pressed: Boolean, faded: Boolean): Int {
        val a = (alpha * (if (faded) 0.45f else 1f) * 255).toInt().coerceIn(0, 255)
        return if (pressed) Color.argb(min(255, a + 70), 255, 255, 255)
        else Color.argb(a, 235, 238, 242)
    }

    private fun isOn(element: ControlElement): Boolean =
        held.contains(element.id) || toggled.contains(element.id)

    companion object {
        /** How long a d-pad bit stays down after the finger left, in milliseconds. */
        private const val DPAD_HOLD_MS = 50L

        /** How often a pending push waits for a playing macro to end, in milliseconds. */
        private const val MACRO_FLUSH_MS = 50L

        /** The extra reach, in dp, a finger gets around a control's drawn edge. */
        private const val TOUCH_SLACK_DP = 6f

        /** Share of the move stick's radius at which auto-run starts, and below which it stops. */
        private const val AUTORUN_ENTER = 0.95f
        private const val AUTORUN_EXIT = 0.85f

        /** The four d-pad bits, in the order the keys are drawn. */
        private val DPAD_KEYS = intArrayOf(
            NativeBridge.UP, NativeBridge.DOWN, NativeBridge.LEFT, NativeBridge.RIGHT,
        )

        /** All four directions at once, the value the d-pad element carries. */
        private val DPAD_BITS =
            NativeBridge.UP or NativeBridge.DOWN or NativeBridge.LEFT or NativeBridge.RIGHT

        // The Xbox 360 pad colours, because the game's own prompts use them
        private const val COLOR_A = 0xFF107C10.toInt()      // Emerald Green
        private const val COLOR_A_GLOW = 0xFF22C55E.toInt()
        private const val COLOR_B = 0xFFB91C1C.toInt()      // Ruby Red
        private const val COLOR_B_GLOW = 0xFFEF4444.toInt()
        private const val COLOR_X = 0xFF1D4ED8.toInt()      // Royal Blue
        private const val COLOR_X_GLOW = 0xFF3B82F6.toInt()
        private const val COLOR_Y = 0xFFD97706.toInt()      // Amber Yellow
        private const val COLOR_Y_GLOW = 0xFFF59E0B.toInt()
        private const val COLOR_RT = 0xFFE11D48.toInt()     // Right trigger
        private const val COLOR_RT_GLOW = 0xFFFB7185.toInt()
        private const val COLOR_LT = 0xFF0EA5E9.toInt()     // Left trigger
        private const val COLOR_LT_GLOW = 0xFF38BDF8.toInt()
        private const val COLOR_BUMPER_GLOW = 0xFF94A3B8.toInt()

        // The PlayStation symbol colours: blue cross, red circle, pink square, green triangle
        private const val PS_CROSS = 0xFF3B5BA9.toInt()
        private const val PS_CROSS_GLOW = 0xFF7DA2F0.toInt()
        private const val PS_CIRCLE = 0xFFB4232F.toInt()
        private const val PS_CIRCLE_GLOW = 0xFFF0626C.toInt()
        private const val PS_SQUARE = 0xFF9D3F8C.toInt()
        private const val PS_SQUARE_GLOW = 0xFFE58FD2.toInt()
        private const val PS_TRIANGLE = 0xFF1E8C6B.toInt()
        private const val PS_TRIANGLE_GLOW = 0xFF4FD1A5.toInt()
    }

    private fun drawButton(canvas: Canvas, element: ControlElement, alpha: Float, faded: Boolean) {
        val r = radius(element)
        val cx = centreX(element)
        val cy = centreY(element)
        val pressed = isOn(element)
        val fadeFactor = if (faded) 0.45f else 1f

        val id = element.id.lowercase()
        val isA = id == "a"
        val isB = id == "b"
        val isX = id == "x"
        val isY = id == "y"
        val isFaceButton = isA || isB || isX || isY
        val isRT = id == "rt"
        val isLT = id == "lt"
        val isBumper = id == "lb" || id == "rb"
        val isThumbClick = id == "l3" || id == "r3"
        val isMenu = id == "start" || id == "back"

        val label = ControlLayout.labelFor(element, playStation)
        val coreColor = when {
            isA -> if (playStation) PS_CROSS else COLOR_A
            isB -> if (playStation) PS_CIRCLE else COLOR_B
            isX -> if (playStation) PS_SQUARE else COLOR_X
            isY -> if (playStation) PS_TRIANGLE else COLOR_Y
            isRT -> COLOR_RT
            isLT -> COLOR_LT
            isBumper -> 0xFF334155.toInt()
            else -> 0xFF1E242C.toInt()
        }

        val glowColor = when {
            isA -> if (playStation) PS_CROSS_GLOW else COLOR_A_GLOW
            isB -> if (playStation) PS_CIRCLE_GLOW else COLOR_B_GLOW
            isX -> if (playStation) PS_SQUARE_GLOW else COLOR_X_GLOW
            isY -> if (playStation) PS_TRIANGLE_GLOW else COLOR_Y_GLOW
            isRT -> COLOR_RT_GLOW
            isLT -> COLOR_LT_GLOW
            isBumper -> COLOR_BUMPER_GLOW
            else -> 0xFF94A3B8.toInt()
        }

        // Pressed radiant aura glow
        if (pressed) {
            fill.color = Color.argb(
                (alpha * fadeFactor * 130).toInt().coerceIn(0, 255),
                Color.red(glowColor), Color.green(glowColor), Color.blue(glowColor),
            )
            canvas.drawCircle(cx, cy, r * 1.15f, fill)
        }

        if (isFaceButton) {
            // Xbox 360 Jewel Face Button
            // 1. Dark bezel collar
            fill.color = Color.argb(
                (alpha * fadeFactor * 140).toInt().coerceIn(0, 255),
                18, 22, 28,
            )
            canvas.drawCircle(cx, cy, r, fill)

            // Bezel rim stroke
            stroke.color = Color.argb(
                (alpha * fadeFactor * 180).toInt().coerceIn(0, 255),
                48, 56, 70,
            )
            stroke.strokeWidth = max(1.5f, r * 0.05f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

            // 2. Translucent jewel dome
            val jewelR = r * 0.84f
            val domeAlpha = if (pressed) 230 else 125
            fill.color = Color.argb(
                (alpha * fadeFactor * domeAlpha).toInt().coerceIn(0, 255),
                Color.red(coreColor), Color.green(coreColor), Color.blue(coreColor),
            )
            canvas.drawCircle(cx, cy, jewelR, fill)

            // Jewel perimeter rim
            stroke.color = Color.argb(
                (alpha * fadeFactor * (if (pressed) 255 else 180)).toInt().coerceIn(0, 255),
                Color.red(glowColor), Color.green(glowColor), Color.blue(glowColor),
            )
            stroke.strokeWidth = max(1.5f, jewelR * 0.08f)
            canvas.drawCircle(cx, cy, jewelR - stroke.strokeWidth * 0.5f, stroke)

            // 3. Specular gloss arc highlight (top curve of the acrylic dome)
            highlightPaint.color = Color.argb(
                (alpha * fadeFactor * 150).toInt().coerceIn(0, 255),
                255, 255, 255,
            )
            highlightPaint.strokeWidth = max(1.5f, jewelR * 0.07f)
            val arcInset = jewelR * 0.22f
            tempRect.set(cx - jewelR + arcInset, cy - jewelR + arcInset * 0.6f, cx + jewelR - arcInset, cy + jewelR - arcInset * 1.4f)
            canvas.drawArc(tempRect, -145f, 110f, false, highlightPaint)

            // 4. The action's name in the game's own words (Passe, Chute, ...),
            //    never a PlayStation symbol or an Xbox letter.
            val ink = Color.argb((alpha * fadeFactor * 255).toInt().coerceIn(0, 255), 255, 255, 255)
            val shadow = Color.argb((alpha * fadeFactor * 140).toInt().coerceIn(0, 255), 0, 0, 0)
            drawActionLabel(canvas, element, cx, cy, jewelR, ink, shadow)
        } else if (isRT || isLT) {
            // Xbox Ergonomic Trigger (RT / LT)
            val fillA = (alpha * fadeFactor * (if (pressed) 190 else 95)).toInt().coerceIn(0, 255)
            fill.color = Color.argb(fillA, Color.red(coreColor), Color.green(coreColor), Color.blue(coreColor))
            canvas.drawCircle(cx, cy, r, fill)

            stroke.color = Color.argb(
                (alpha * fadeFactor * (if (pressed) 255 else 170)).toInt().coerceIn(0, 255),
                Color.red(glowColor), Color.green(glowColor), Color.blue(glowColor),
            )
            stroke.strokeWidth = max(2f, r * 0.065f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

            text.textSize = r * 0.58f
            text.color = Color.WHITE
            canvas.drawText(label, cx, cy - (text.descent() + text.ascent()) * 0.5f, text)

            if (element.toggle && toggled.contains(element.id)) {
                fill.color = Color.argb(255, 56, 189, 248)
                canvas.drawCircle(cx, cy - r * 0.55f, 3.5f * density, fill)
            }
        } else if (isBumper) {
            // Xbox Bumper (LB / RB)
            val fillA = (alpha * fadeFactor * (if (pressed) 180 else 85)).toInt().coerceIn(0, 255)
            fill.color = Color.argb(fillA, 30, 38, 48)
            canvas.drawCircle(cx, cy, r, fill)

            stroke.color = Color.argb(
                (alpha * fadeFactor * (if (pressed) 240 else 140)).toInt().coerceIn(0, 255),
                Color.red(glowColor), Color.green(glowColor), Color.blue(glowColor),
            )
            stroke.strokeWidth = max(1.5f, r * 0.055f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

            text.textSize = r * (if (element.sub.isEmpty()) 0.52f else 0.46f)
            text.color = Color.WHITE
            val labelY = if (element.sub.isEmpty()) cy - (text.descent() + text.ascent()) * 0.5f else cy - r * 0.06f
            canvas.drawText(label, cx, labelY, text)
            if (element.sub.isNotEmpty()) {
                subText.textSize = r * 0.27f
                subText.color = Color.argb((alpha * fadeFactor * 220).toInt().coerceIn(0, 255), 226, 232, 240)
                canvas.drawText(element.sub, cx, cy + r * 0.44f, subText)
            }
        } else if (isThumbClick) {
            // Thumbstick Click (L3 / R3)
            val fillA = (alpha * fadeFactor * (if (pressed) 180 else 80)).toInt().coerceIn(0, 255)
            fill.color = Color.argb(fillA, 24, 30, 38)
            canvas.drawCircle(cx, cy, r, fill)

            stroke.color = Color.argb(
                (alpha * fadeFactor * (if (pressed) 230 else 130)).toInt().coerceIn(0, 255),
                100, 116, 139,
            )
            stroke.strokeWidth = max(1.5f, r * 0.05f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

            val tag = element.label

            text.textSize = r * 0.50f
            text.color = Color.WHITE
            canvas.drawText(tag, cx, cy - (text.descent() + text.ascent()) * 0.5f, text)
        } else if (isMenu) {
            // Start (▶) / Back (◀◀)
            val fillA = (alpha * fadeFactor * (if (pressed) 180 else 75)).toInt().coerceIn(0, 255)
            fill.color = Color.argb(fillA, 22, 27, 34)
            canvas.drawCircle(cx, cy, r, fill)

            stroke.color = Color.argb(
                (alpha * fadeFactor * (if (pressed) 230 else 120)).toInt().coerceIn(0, 255),
                100, 116, 139,
            )
            stroke.strokeWidth = max(1.5f, r * 0.045f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

            text.textSize = r * (if (label.length > 5) 0.26f else 0.32f)
            text.color = Color.WHITE
            canvas.drawText(label, cx, cy - (text.descent() + text.ascent()) * (if (element.sub.isEmpty()) 0.5f else 1.1f), text)
            if (element.sub.isNotEmpty()) {
                subText.textSize = r * 0.24f
                subText.color = Color.argb((alpha * fadeFactor * 200).toInt().coerceIn(0, 255), 148, 163, 184)
                canvas.drawText(element.sub, cx, cy + r * 0.45f, subText)
            }
        } else {
            // Fallback general button
            fill.color = Color.argb((alpha * fadeFactor * (if (pressed) 160 else 75)).toInt().coerceIn(0, 255), 18, 22, 28)
            canvas.drawCircle(cx, cy, r, fill)
            stroke.color = shade(alpha, pressed, faded)
            stroke.strokeWidth = max(1.5f, r * 0.055f)
            canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)
            text.color = shade(alpha, pressed, faded)
            text.textSize = r * (if (element.label.length > 2) 0.52f else 0.8f)
            canvas.drawText(element.label, cx, cy - (text.descent() + text.ascent()) * 0.5f, text)
        }
    }

    /**
     * The action's name on a face button. Attack or defence follows
     * [possession]; while it is unknown the attack name is large and the
     * defence name sits small underneath. A button with no defensive use shown
     * keeps its attack name, dimmed, while defending.
     */
    private fun drawActionLabel(
        canvas: Canvas, element: ControlElement, cx: Float, cy: Float, r: Float, ink: Int, shadow: Int,
    ) {
        val actions = ButtonActions.face(element.id)
        val attack = actions?.attack?.name ?: element.label
        val defense = actions?.defense?.name
        val dim = possession == Possession.DEFENSE && defense == null
        val main = if (possession == Possession.DEFENSE && defense != null) defense else attack
        val small = if (possession == Possession.UNKNOWN) defense else null
        val color = if (dim) Color.argb((Color.alpha(ink) * 0.45f).toInt(), 255, 255, 255) else ink

        val lines = fitLines(main, r * 1.7f, r * (if (small != null) 0.40f else 0.46f), 3)
        val lineHeight = text.textSize * 1.08f
        val shift = if (small != null) -r * 0.14f else 0f
        val firstBaseline = cy + shift - lineHeight * (lines.size - 1) / 2f -
            (text.descent() + text.ascent()) * 0.5f
        for ((index, line) in lines.withIndex()) {
            val y = firstBaseline + index * lineHeight
            text.color = shadow
            canvas.drawText(line, cx, y + 1.2f * density, text)
            text.color = color
            canvas.drawText(line, cx, y, text)
        }
        if (small != null) {
            subText.textSize = r * 0.27f
            subText.color = Color.argb((Color.alpha(ink) * 0.75f).toInt(), 255, 255, 255)
            canvas.drawText(small, cx, cy + r * 0.58f, subText)
        }
    }

    /** Wraps [label] by words into at most [maxLines] lines no wider than [maxWidth], shrinking the text until it fits. */
    private fun fitLines(label: String, maxWidth: Float, startSize: Float, maxLines: Int): List<String> {
        var size = startSize
        val smallest = 8f * density
        while (true) {
            text.textSize = size
            val lines = wrapWords(label, maxWidth)
            val fits = lines.size <= maxLines && lines.all { text.measureText(it) <= maxWidth }
            if (fits || size <= smallest) return lines
            size *= 0.9f
        }
    }

    private fun wrapWords(label: String, maxWidth: Float): List<String> {
        val lines = ArrayList<String>()
        var current = ""
        for (word in label.split(' ')) {
            val trial = if (current.isEmpty()) word else "$current $word"
            if (current.isNotEmpty() && text.measureText(trial) > maxWidth) {
                lines.add(current)
                current = word
            } else {
                current = trial
            }
        }
        if (current.isNotEmpty()) lines.add(current)
        return lines
    }

    /** The PlayStation face symbol for a face button's id, drawn as lines so no font is needed. */
    private fun drawPsSymbol(canvas: Canvas, id: String, cx: Float, cy: Float, size: Float, color: Int) {
        highlightPaint.color = color
        highlightPaint.strokeWidth = max(1.5f, size * 0.32f)
        when (id) {
            "a" -> {
                canvas.drawLine(cx - size, cy - size, cx + size, cy + size, highlightPaint)
                canvas.drawLine(cx - size, cy + size, cx + size, cy - size, highlightPaint)
            }
            "b" -> canvas.drawCircle(cx, cy, size, highlightPaint)
            "x" -> canvas.drawRect(cx - size * 0.9f, cy - size * 0.9f, cx + size * 0.9f, cy + size * 0.9f, highlightPaint)
            "y" -> {
                path.reset()
                path.moveTo(cx, cy - size * 1.05f)
                path.lineTo(cx + size * 1.1f, cy + size * 0.85f)
                path.lineTo(cx - size * 1.1f, cy + size * 0.85f)
                path.close()
                canvas.drawPath(path, highlightPaint)
            }
        }
    }

    private fun drawStick(canvas: Canvas, element: ControlElement, alpha: Float, faded: Boolean) {
        val r = radius(element)
        val cx = centreX(element)
        val cy = centreY(element)
        val fadeFactor = if (faded) 0.45f else 1f
        val position = stickPositions[element.id]
        val isDeflected = position != null

        // 1. Outer socket base (metallic dish)
        fill.color = Color.argb((alpha * fadeFactor * 75).toInt().coerceIn(0, 255), 16, 20, 26)
        canvas.drawCircle(cx, cy, r, fill)

        // Outer socket rim stroke
        stroke.color = Color.argb((alpha * fadeFactor * 130).toInt().coerceIn(0, 255), 45, 55, 70)
        stroke.strokeWidth = max(1.5f, r * 0.035f)
        canvas.drawCircle(cx, cy, r - stroke.strokeWidth * 0.5f, stroke)

        // 4 Cardinal Guide Notches on the outer socket perimeter (Xbox stick housing style)
        val notchLen = r * 0.10f
        notchPaint.color = Color.argb((alpha * fadeFactor * 160).toInt().coerceIn(0, 255), 70, 85, 105)
        notchPaint.strokeWidth = max(1.5f, 2f * density)
        // Top
        canvas.drawLine(cx, cy - r, cx, cy - r + notchLen, notchPaint)
        // Bottom
        canvas.drawLine(cx, cy + r - notchLen, cx, cy + r, notchPaint)
        // Left
        canvas.drawLine(cx - r, cy, cx - r + notchLen, cy, notchPaint)
        // Right
        canvas.drawLine(cx + r - notchLen, cy, cx + r, cy, notchPaint)

        // 2. Knob position
        val knobX = cx + (position?.get(0) ?: 0f) * r * 0.62f
        val knobY = cy - (position?.get(1) ?: 0f) * r * 0.62f

        // Directional deflection vector glow
        if (isDeflected) {
            val stickDx = knobX - cx
            val stickDy = knobY - cy
            val dist = hypot(stickDx, stickDy)
            if (dist > 4f * density) {
                notchPaint.color = Color.argb((alpha * fadeFactor * 100).toInt().coerceIn(0, 255), 16, 124, 16)
                notchPaint.strokeWidth = max(2f, 3f * density)
                canvas.drawLine(cx, cy, knobX, knobY, notchPaint)
            }
        }

        // 3. Xbox 360 Thumbstick Cap / Knob
        val knobR = r * 0.38f

        // Outer rubber traction ring
        fill.color = Color.argb((alpha * fadeFactor * (if (isDeflected) 240 else 210)).toInt().coerceIn(0, 255), 36, 42, 52)
        canvas.drawCircle(knobX, knobY, knobR, fill)

        // Raised outer rim stroke
        stroke.color = Color.argb((alpha * fadeFactor * (if (isDeflected) 220 else 160)).toInt().coerceIn(0, 255), 68, 78, 94)
        stroke.strokeWidth = max(1.5f, knobR * 0.08f)
        canvas.drawCircle(knobX, knobY, knobR - stroke.strokeWidth * 0.5f, stroke)

        // Inner concave depression bowl
        val dishR = knobR * 0.72f
        fill.color = Color.argb((alpha * fadeFactor * 240).toInt().coerceIn(0, 255), 20, 24, 30)
        canvas.drawCircle(knobX, knobY, dishR, fill)

        // Inner dish bevel
        stroke.color = Color.argb((alpha * fadeFactor * 100).toInt().coerceIn(0, 255), 12, 14, 18)
        stroke.strokeWidth = max(1f, 1.5f * density)
        canvas.drawCircle(knobX, knobY, dishR, stroke)

        // 4. Center label when idle ("LS" or "RS")
        if (!isDeflected) {
            subText.textSize = dishR * 0.34f
            subText.color = Color.argb((alpha * fadeFactor * 130).toInt().coerceIn(0, 255), 148, 163, 184)
            canvas.drawText(ControlLayout.labelFor(element, playStation), knobX, knobY - (subText.descent() + subText.ascent()) * 0.5f, subText)
        }

        // 5. The 4 Signature Xbox Rubber Grip Dimples/Dots (Top, Bottom, Left, Right)
        val dotOffset = knobR * 0.44f
        val dotRadius = max(2f, 2.8f * density)

        dimplePaint.style = Paint.Style.FILL
        dimplePaint.color = Color.argb((alpha * fadeFactor * (if (isDeflected) 230 else 170)).toInt().coerceIn(0, 255), 88, 100, 118)

        // Top dot
        canvas.drawCircle(knobX, knobY - dotOffset, dotRadius, dimplePaint)
        // Bottom dot
        canvas.drawCircle(knobX, knobY + dotOffset, dotRadius, dimplePaint)
        // Left dot
        canvas.drawCircle(knobX - dotOffset, knobY, dotRadius, dimplePaint)
        // Right dot
        canvas.drawCircle(knobX + dotOffset, knobY, dotRadius, dimplePaint)
    }

    /**
     * The d-pad as a DualShock has it: four separate rounded keys in a cross,
     * no base dish, an arrow on each pointing out. One element, so the editor
     * moves and sizes the whole cross at once. The label and the square
     * selection ring are for the editor only.
     */
    private fun drawDpad(canvas: Canvas, element: ControlElement, alpha: Float, faded: Boolean) {
        val size = element.sizeDp * density
        val half = size * 0.5f
        val cx = centreX(element)
        val cy = centreY(element)
        val left = cx - half
        val top = cy - half
        val fadeFactor = if (faded) 0.45f else 1f
        val pressed = (dpadBits[element.id] ?: 0) and DPAD_BITS

        // The keys have a real gap, but light the pressed one last anyway: a
        // neighbour is never drawn over it.
        for (bit in DPAD_KEYS) {
            if (bit != pressed) drawDpadKey(canvas, left, top, size, bit, false, alpha, fadeFactor)
        }
        if (pressed != 0) {
            drawDpadKey(canvas, left, top, size, pressed, true, alpha, fadeFactor)
        }

        if (!editing) return
        if (element === selected) {
            stroke.color = Color.argb(230, 120, 200, 120)
            stroke.strokeWidth = 2.5f * density
            box.set(left, top, cx + half, cy + half)
            canvas.drawRoundRect(box, 16f * density, 16f * density, stroke)
        }
        text.textSize = 11f * density
        text.color = Color.argb((alpha * fadeFactor * 240).toInt().coerceIn(0, 255), 203, 213, 225)
        canvas.drawText(element.label, cx, cy + half + 15f * density, text)
    }

    /** One key of the cross: a rounded square, its arrow, and the light when it is down. */
    private fun drawDpadKey(
        canvas: Canvas, left: Float, top: Float, size: Float,
        bit: Int, pressed: Boolean, alpha: Float, fadeFactor: Float,
    ) {
        val key = size * DpadGeometry.KEY
        val corner = key * DpadGeometry.CORNER
        val x = when (bit) {
            NativeBridge.UP, NativeBridge.DOWN -> left + size * DpadGeometry.OFFSET
            NativeBridge.LEFT -> left + size * DpadGeometry.EDGE
            else -> left + size * (1f - DpadGeometry.EDGE - DpadGeometry.KEY)
        }
        val y = when (bit) {
            NativeBridge.UP -> top + size * DpadGeometry.EDGE
            NativeBridge.DOWN -> top + size * (1f - DpadGeometry.EDGE - DpadGeometry.KEY)
            else -> top + size * DpadGeometry.OFFSET
        }
        box.set(x, y, x + key, y + key)
        fill.color = if (pressed) {
            Color.argb((alpha * fadeFactor * 220).toInt().coerceIn(0, 255), 71, 85, 105)
        } else {
            Color.argb((alpha * fadeFactor * 140).toInt().coerceIn(0, 255), 24, 30, 38)
        }
        canvas.drawRoundRect(box, corner, corner, fill)

        stroke.color = if (pressed) {
            Color.argb((alpha * fadeFactor * 255).toInt().coerceIn(0, 255), 255, 255, 255)
        } else {
            Color.argb((alpha * fadeFactor * 128).toInt().coerceIn(0, 255), 148, 163, 184)
        }
        stroke.strokeWidth = max(1f, 1.5f * density)
        canvas.drawRoundRect(box, corner, corner, stroke)

        // The arrow, drawn as a triangle so no font is needed.
        val arrow = key * 0.42f
        val ax = x + key * 0.5f
        val ay = y + key * 0.5f
        path.reset()
        when (bit) {
            NativeBridge.UP -> {
                path.moveTo(ax, ay - arrow * 0.45f)
                path.lineTo(ax + arrow * 0.5f, ay + arrow * 0.35f)
                path.lineTo(ax - arrow * 0.5f, ay + arrow * 0.35f)
            }
            NativeBridge.DOWN -> {
                path.moveTo(ax, ay + arrow * 0.45f)
                path.lineTo(ax + arrow * 0.5f, ay - arrow * 0.35f)
                path.lineTo(ax - arrow * 0.5f, ay - arrow * 0.35f)
            }
            NativeBridge.LEFT -> {
                path.moveTo(ax - arrow * 0.45f, ay)
                path.lineTo(ax + arrow * 0.35f, ay + arrow * 0.5f)
                path.lineTo(ax + arrow * 0.35f, ay - arrow * 0.5f)
            }
            else -> {
                path.moveTo(ax + arrow * 0.45f, ay)
                path.lineTo(ax - arrow * 0.35f, ay + arrow * 0.5f)
                path.lineTo(ax - arrow * 0.35f, ay - arrow * 0.5f)
            }
        }
        path.close()
        fill.color = if (pressed) {
            Color.argb((alpha * fadeFactor * 255).toInt().coerceIn(0, 255), 255, 255, 255)
        } else {
            Color.argb((alpha * fadeFactor * 230).toInt().coerceIn(0, 255), 203, 213, 225)
        }
        canvas.drawPath(path, fill)
    }

    private fun drawLook(canvas: Canvas, element: ControlElement, faded: Boolean) {
        // Invisible while playing: it is a region, not a control.
        if (!editing) return
        rectOf(element, box)
        dashed.color = if (faded) Color.argb(90, 120, 170, 255) else Color.argb(170, 120, 170, 255)
        canvas.drawRoundRect(box, 14f * density, 14f * density, dashed)
        text.color = dashed.color
        text.textSize = 15f * density
        canvas.drawText(element.label, box.centerX(), box.centerY(), text)
    }

    private fun drawSelection(canvas: Canvas, element: ControlElement) {
        stroke.color = Color.argb(230, 120, 200, 120)
        stroke.strokeWidth = 2.5f * density
        if (element.kind == ControlKind.LOOK) {
            rectOf(element, box)
            box.inset(-6f * density, -6f * density)
            canvas.drawRoundRect(box, 16f * density, 16f * density, stroke)
        } else {
            canvas.drawCircle(centreX(element), centreY(element), radius(element) + 7f * density, stroke)
        }
    }

    /** Used by the editor's panel to keep the drawing in step with a slider. */
    fun refresh() = invalidate()
}
