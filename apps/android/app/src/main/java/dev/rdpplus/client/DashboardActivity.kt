package dev.rdpplus.client

import android.app.Activity
import android.content.Intent
import android.graphics.Color
import android.os.Bundle
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.*
import org.json.JSONArray
import org.json.JSONObject
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/** Home screen: the connect form and one-tap saved devices are the default page,
 *  so a session never starts with a tab click. Tabs only hold lower-frequency views. */
class DashboardActivity : Activity() {
    private val diagnosticUploadInProgress = AtomicBoolean(false)
    private val io = Executors.newSingleThreadExecutor()
    private lateinit var store: DeviceAccount
    private var profile = JSONObject()
    private var profileReady = false
    private lateinit var column: LinearLayout
    private lateinit var devices: LinearLayout
    private lateinit var saved: LinearLayout
    private lateinit var account: Button
    private lateinit var accountAction: Button
    private lateinit var status: TextView
    private lateinit var device: EditText
    private lateinit var code: EditText
    private lateinit var remember: CheckBox
    private lateinit var quality: Spinner
    private lateinit var progress: ProgressBar
    private val tabs = mutableListOf<Button>()
    private val tabGlyphs = listOf(Glyph.DEVICE, Glyph.USER)
    private val pages = mutableListOf<LinearLayout>()
    private var currentPage = 0
    private var pending = 0
    private var feedback: TextView? = null
    private lateinit var homeLayout: HomeLayout
    private lateinit var lastUpdated: TextView
    private lateinit var localInfo: TextView
    private lateinit var connectButton: Button
    private var selectedDevice: String? = null
    private var deviceItems = JSONArray()
    private val savedStates=linkedMapOf<String,JSONObject>()
    private val savedFailures=linkedMapOf<String,String>()
    private var deviceUpdatedAt = 0L
    private var deviceFailure: String? = null
    private lateinit var recent: LinearLayout
    private val main = android.os.Handler(android.os.Looper.getMainLooper())
    private var foreground=false
    private var refreshing=false
    private var lastRefresh=0L
    private var actionSource:View?=null
    private val activeSources=linkedSetOf<View>()
    private val rendered=java.util.IdentityHashMap<LinearLayout,List<DashboardUpdates.Row>>()
    private val rowViews=java.util.IdentityHashMap<LinearLayout,MutableMap<String,View>>()
    private val feedbackTimers=java.util.IdentityHashMap<TextView,Runnable>()
    private lateinit var trusted:LinearLayout
    private var trustedItems=JSONArray()
    private val refreshTick=object:Runnable {
        override fun run() {
            if(DashboardUpdates.due(foreground,refreshing,android.os.SystemClock.elapsedRealtime(),lastRefresh,false))refreshDevices()
            if(foreground)main.postDelayed(this,1000)
        }
    }
    private fun displayRows(host:LinearLayout,entries:List<Pair<DashboardUpdates.Row,()->View>>) {
        val fresh=entries.map { it.first };val before=rendered[host].orEmpty()
        val delta=DashboardUpdates.diff(before,fresh);if(delta.unchanged)return
        val views=rowViews.getOrPut(host) { linkedMapOf() }
        for(key in delta.removed)views.remove(key)?.let { host.removeView(it) }
        for((row,build)in entries)if(row.key in delta.changed) {
            val previous=views[row.key]
            val focusPath=mutableListOf<Int>();var focus=previous?.findFocus();val hadFocus=focus!=null
            while(focus!=null && focus!==previous) { val parent=focus.parent as? ViewGroup ?: break;focusPath.add(0,parent.indexOfChild(focus));focus=parent }
            val at=previous?.let { host.indexOfChild(it) } ?: host.childCount
            if(previous!=null)host.removeView(previous)
            val view=build();host.addView(view,at.coerceAtMost(host.childCount));views[row.key]=view
            if(hadFocus) { var target:View=view;for(index in focusPath) { val group=target as? ViewGroup ?: break;if(index !in 0 until group.childCount)break;target=group.getChildAt(index) };target.requestFocus() }
        }
        if(delta.orderChanged)for((at,row)in fresh.withIndex()) {
            val view=views.getValue(row.key)
            if(host.indexOfChild(view)!=at) { host.removeView(view);host.addView(view,at) }
        }
        rendered[host]=fresh
    }
    private fun expireFeedback(target:TextView) {
        feedbackTimers.remove(target)?.let { main.removeCallbacks(it) }
        val task=Runnable { target.text="";target.visibility=View.GONE;feedbackTimers.remove(target) }
        feedbackTimers[target]=task;main.postDelayed(task,4000)
    }
    private fun feedbackAt(view: View) {
        var at: View?=view
        while(at!=null) {
            if(at.tag is TextView) {
                val target=at.tag as TextView
                if(target.parent==null && at is ViewGroup) {
                    val host=if(at is LinearLayout && at.orientation==LinearLayout.HORIZONTAL && at.getChildAt(0) is LinearLayout)at.getChildAt(0) as ViewGroup else at
                    host.addView(target)
                }
                feedback=target;return
            }
            at=at.parent as? View
        }
        feedback=null
    }
    private fun showFeedback(message:String,error:Boolean=true) {
        val color=if(error)UiTheme.danger else UiTheme.muted
        status.text=message;status.setTextColor(color);status.visibility=if(message.isNotEmpty())View.VISIBLE else View.GONE
        feedback?.apply { text=message;setTextColor(color);visibility=View.VISIBLE;expireFeedback(this) }
        if(message.isNotEmpty())expireFeedback(status)
    }
    private var authBusy = false
    private val disabled = linkedMapOf<View, Boolean>()
    private val qualityValues = QualityTiers.values
    /** The stored tier value; 0.3.29 and earlier stored a list position under "quality". */
    private fun savedQuality(): String {
        val prefs = getSharedPreferences("connection", MODE_PRIVATE)
        return prefs.getString("qualityValue", null)
            ?: if (prefs.contains("quality")) QualityTiers.fromOldPosition(prefs.getInt("quality", 0)) else QualityTiers.DEFAULT
    }
    private fun dp(v: Int) = UiTheme.dp(this, v)

    // ---------- Reusable light-theme components ----------
    private fun label(value: String, size: Float = 14f, color: Int = UiTheme.ink, bold: Boolean = false) =
        TextView(this).apply {
            text = value
            textSize = size
            setTextColor(color)
            typeface = UiTheme.sans(bold)
            includeFontPadding = false
        }

    private fun text(value: String, size: Float = 14f, color: Int = UiTheme.ink) =
        label(value, size, color).apply { setPadding(0, dp(5), 0, dp(5)) }

    /** Serif display face for card titles: the one strong typographic voice of the dashboard. */
    private fun display(value: String, size: Float = 17f, color: Int = UiTheme.ink) =
        label(value, size, color).apply { typeface = UiTheme.serif() }

    private fun stack() = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }

    private fun hairline(inset: Int = 0) = View(this).apply {
        setBackgroundColor(UiTheme.line)
        layoutParams = LinearLayout.LayoutParams(-1, maxOf(1, dp(1))).apply {
            leftMargin = dp(inset); rightMargin = dp(inset)
        }
    }

    private fun pill(value: String, ink: Int, bg: Int, border: Int? = null) = label(value, 11.5f, ink, true).apply {
        setPadding(dp(9), dp(4), dp(9), dp(4))
        background = UiTheme.shape(this@DashboardActivity, bg, 9, border)
    }

    private fun button(value: String, primary: Boolean = false, action: () -> Unit) = Button(this).apply {
        text = value
        isAllCaps = false
        textSize = 15f
        typeface = UiTheme.sans(bold = true)
        letterSpacing = 0.02f
        minWidth = 0
        minimumWidth = 0
        minHeight = 0
        minimumHeight = 0
        stateListAnimator = null
        elevation = 0f
        setPadding(dp(16), 0, dp(16), 0)
        background = UiTheme.buttonBackground(this@DashboardActivity, primary)
        setTextColor(UiTheme.buttonText(primary))
        setOnClickListener { if (isEnabled) { actionSource = this; feedbackAt(this); action() } }
        layoutParams = LinearLayout.LayoutParams(-1, dp(52)).apply { topMargin = dp(10) }
    }

    private fun secondaryButton(value: String, glyph: Glyph, action: () -> Unit) = Button(this).apply {
        text = value
        isAllCaps = false
        textSize = 13f
        typeface = UiTheme.sans(bold = true)
        gravity = Gravity.CENTER
        minWidth = 0
        minimumWidth = 0
        minHeight = 0
        minimumHeight = 0
        stateListAnimator = null
        elevation = 0f
        setPadding(dp(10), 0, dp(12), 0)
        setCompoundDrawablesRelativeWithIntrinsicBounds(GlyphDrawable(this@DashboardActivity, glyph, UiTheme.brand, 16), null, null, null)
        compoundDrawablePadding = dp(6)
        background = UiTheme.pressable(this@DashboardActivity, UiTheme.softer, UiTheme.soft, UiTheme.RADIUS_CHIP, UiTheme.line)
        setTextColor(UiTheme.brandDeep)
        setOnClickListener { if (isEnabled) { actionSource = this; feedbackAt(this); action() } }
        layoutParams = LinearLayout.LayoutParams(0, dp(46), 1f)
    }

    private fun compactButton(value: String, action: () -> Unit) = Button(this).apply {
        text = value
        isAllCaps = false
        textSize = 12.5f
        typeface = UiTheme.sans(bold = true)
        minWidth = 0
        minimumWidth = 0
        minHeight = 0
        minimumHeight = 0
        stateListAnimator = null
        elevation = 0f
        setPadding(dp(13), 0, dp(13), 0)
        background = UiTheme.pressable(this@DashboardActivity, UiTheme.softer, UiTheme.soft, 10, UiTheme.line)
        setTextColor(UiTheme.brandDeep)
        setOnClickListener { if (isEnabled) { actionSource = this; feedbackAt(this); action() } }
        layoutParams = LinearLayout.LayoutParams(-2, dp(42))
    }

    private fun input(hint: String, password: Boolean = false) = EditText(this).apply {
        this.hint = hint
        setSingleLine()
        textSize = 16f
        setTextColor(UiTheme.ink)
        setHintTextColor(UiTheme.muted)
        setPadding(dp(14), dp(9), dp(14), dp(9))
        background = UiTheme.pressable(this@DashboardActivity, UiTheme.surfaceSoft, UiTheme.brandWash, UiTheme.RADIUS_FIELD, UiTheme.line, Color.argb(16, 17, 120, 105))
        inputType = if (password) InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        else InputType.TYPE_CLASS_TEXT
        isSaveEnabled = false
        importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO
        layoutParams = LinearLayout.LayoutParams(-1, dp(54)).apply { topMargin = dp(7); bottomMargin = dp(4) }
    }

    private fun field(key: String, view: View) = stack().apply {
        addView(label(key, 11.5f, UiTheme.muted, true).apply { letterSpacing = 0.06f })
        addView(view, LinearLayout.LayoutParams(-1, dp(54)).apply { topMargin = dp(5) })
    }

    private fun spinner(items: Array<String>) = Spinner(this).apply {
        minimumHeight = dp(46)
        // The collapsed view and the dropdown list both use the shared light palette.
        adapter = object : ArrayAdapter<String>(this@DashboardActivity, android.R.layout.simple_spinner_dropdown_item, items) {
            override fun getView(position: Int, convertView: View?, parent: ViewGroup): View =
                themedSpinnerItem(super.getView(position, convertView, parent))
            override fun getDropDownView(position: Int, convertView: View?, parent: ViewGroup): View =
                themedSpinnerItem(super.getDropDownView(position, convertView, parent))
        }
        background = UiTheme.pressable(this@DashboardActivity, UiTheme.surfaceSoft, UiTheme.surfaceMuted, UiTheme.RADIUS_CHIP, UiTheme.line)
        setPopupBackgroundDrawable(UiTheme.shape(this@DashboardActivity, UiTheme.surface, UiTheme.RADIUS_FIELD, UiTheme.line))
        setPadding(dp(12), dp(4), dp(8), dp(4))
        layoutParams = LinearLayout.LayoutParams(-1, -2)
    }

    private fun themedSpinnerItem(view: View): View {
        (view as? TextView)?.apply {
            minimumHeight=dp(48)
            setTextColor(UiTheme.ink)
            setHintTextColor(UiTheme.muted)
            textSize = 13.5f
            setPadding(dp(12), dp(8), dp(12), dp(8))
        }
        return view
    }

    /** Card title row: glyph tile + serif title + optional count pill and trailing action. */
    private fun heading(
        value: String,
        actionLabel: String? = null,
        glyph: Glyph? = null,
        count: String? = null,
        action: () -> Unit = {}
    ) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, 0, 0, dp(10))
        if (glyph != null) {
            addView(glyphTile(this@DashboardActivity, glyph, UiTheme.brandDeep, UiTheme.soft, 32, 17),
                LinearLayout.LayoutParams(dp(32), dp(32)).apply { rightMargin = dp(10) })
        }
        addView(display(value, 17f), LinearLayout.LayoutParams(-2, -2))
        if (count != null) addView(pill(count, UiTheme.brandDeep, UiTheme.soft), LinearLayout.LayoutParams(-2, -2).apply {
            leftMargin = dp(8)
        })
        addView(View(this@DashboardActivity), LinearLayout.LayoutParams(0, 1, 1f))
        if (actionLabel != null) addView(compactButton(actionLabel, action))
    }

    private fun card() = stack().apply {
        setPadding(dp(20), dp(17), dp(20), dp(18))
        background = UiTheme.card(this@DashboardActivity)
        tag = text("",12.5f).apply { visibility=View.GONE }
        elevation = dp(3).toFloat()
        layoutParams = LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(16) }
    }

    private fun empty(value: String) = label(value, 12.5f, UiTheme.muted).apply {
        gravity = Gravity.CENTER
        setLineSpacing(dp(2).toFloat(), 1f)
        setPadding(dp(18), dp(24), dp(18), dp(24))
        background = UiTheme.shape(this@DashboardActivity, UiTheme.softer, 16, UiTheme.line)
        layoutParams = LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(10) }
    }

    /** Device row: monitor tile with an online dot, name, status line and trailing actions. */
    private fun rowCard(name: String, detail: String, detailColor: Int) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(12), dp(11), dp(8), dp(11))
        background = UiTheme.pressable(this@DashboardActivity, UiTheme.surface, UiTheme.surfaceSoft, UiTheme.RADIUS_TILE, UiTheme.line)
        tag = text("",12.5f).apply { visibility=View.GONE }
        layoutParams = LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(9) }
        val onlineBadge = detailColor == UiTheme.success
        addView(FrameLayout(this@DashboardActivity).apply {
            background = UiTheme.shape(
                this@DashboardActivity,
                if (onlineBadge) UiTheme.soft else UiTheme.surfaceSoft,
                UiTheme.RADIUS_CHIP + 1,
                if (onlineBadge) UiTheme.softBorder else UiTheme.line
            )
            addView(IconView(this@DashboardActivity, Glyph.DEVICE, if (onlineBadge) UiTheme.brandDeep else UiTheme.muted, 21),
                FrameLayout.LayoutParams(dp(21), dp(21), Gravity.CENTER))
            addView(View(this@DashboardActivity).apply {
                background = UiTheme.dot(this@DashboardActivity, if (onlineBadge) UiTheme.success else UiTheme.muted, 9, UiTheme.surface)
            }, FrameLayout.LayoutParams(dp(10), dp(10), Gravity.BOTTOM or Gravity.END).apply {
                setMargins(0, 0, dp(1), dp(1))
            })
        }, LinearLayout.LayoutParams(dp(43), dp(43)).apply { rightMargin = dp(12) })
        addView(stack().apply {
            addView(label(name, 15f, UiTheme.ink, true).apply {
                setSingleLine()
                ellipsize = android.text.TextUtils.TruncateAt.END
                tooltipText = name
            })
            addView(label(detail, 12f, detailColor).apply {
                setPadding(0, dp(3), 0, 0)
                setSingleLine()
                ellipsize = android.text.TextUtils.TruncateAt.END
            })
        }, LinearLayout.LayoutParams(0, -2, 1f))
    }

    private fun rowButton(value: String, primary: Boolean, action: () -> Unit) = Button(this).apply {
        text = value
        isAllCaps = false
        textSize = 12.5f
        typeface = UiTheme.sans(bold = primary)
        minWidth = 0
        minimumWidth = 0
        minHeight = dp(44)
        minimumHeight = dp(44)
        stateListAnimator = null
        elevation = 0f
        setPadding(dp(14), 0, dp(14), 0)
        background = UiTheme.buttonBackground(this@DashboardActivity, primary)
        setTextColor(UiTheme.buttonText(primary))
        setOnClickListener { if (isEnabled) { actionSource=this;feedbackAt(this);action() } }
        layoutParams = LinearLayout.LayoutParams(-2, dp(44)).apply { leftMargin = dp(6) }
    }

    /** Setting row inside a card: glyph tile, title/subtitle and a trailing chevron. */
    private fun listRow(glyph: Glyph, title: String, subtitle: String? = null, action: () -> Unit) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(6), dp(10), dp(4), dp(10))
        background = UiTheme.pressable(this@DashboardActivity, Color.TRANSPARENT, UiTheme.surfaceSoft, UiTheme.RADIUS_CHIP, null)
        isClickable = true
        isFocusable = true
        minimumHeight = dp(56)
        addView(glyphTile(this@DashboardActivity, glyph, UiTheme.brandDeep, UiTheme.soft, 36, 18),
            LinearLayout.LayoutParams(dp(36), dp(36)).apply { rightMargin = dp(12) })
        addView(stack().apply {
            addView(label(title, 14f, UiTheme.ink, true))
            if (subtitle != null) addView(label(subtitle, 11.5f, UiTheme.muted).apply { setPadding(0, dp(3), 0, 0) })
        }, LinearLayout.LayoutParams(0, -2, 1f))
        addView(IconView(this@DashboardActivity, Glyph.CHEVRON, UiTheme.lineStrong, 16),
            LinearLayout.LayoutParams(dp(16), dp(16)).apply { leftMargin = dp(8) })
        setOnClickListener { if (isEnabled) { actionSource = this; feedbackAt(this); action() } }
        layoutParams = LinearLayout.LayoutParams(-1, -2)
    }

    private fun pageContainer() = stack().apply {
        setPadding(dp(18), dp(2), dp(18), dp(26))
        layoutParams = LinearLayout.LayoutParams(-1, -2)
    }

    private fun tipCard(title: String, body: String) = stack().apply {
        setPadding(dp(15), dp(13), dp(15), dp(13))
        background = UiTheme.shape(this@DashboardActivity, UiTheme.softer, UiTheme.RADIUS_CHIP + 2, UiTheme.line)
        layoutParams = LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12); bottomMargin = dp(4) }
        addView(LinearLayout(this@DashboardActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(IconView(this@DashboardActivity, Glyph.INFO, UiTheme.brandDeep, 15),
                LinearLayout.LayoutParams(dp(15), dp(15)).apply { rightMargin = dp(7) })
            addView(label(title, 13f, UiTheme.brandDeep, true), LinearLayout.LayoutParams(0, -2, 1f))
        })
        addView(label(body, 11.5f, UiTheme.muted).apply {
            setPadding(0, dp(6), 0, 0)
            setLineSpacing(dp(2).toFloat(), 1f)
        })
    }

    private fun heroBand(title: String, subtitle: String) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(16), dp(15), dp(16), dp(15))
        background = UiTheme.gradient(this@DashboardActivity, Color.rgb(30, 140, 121), UiTheme.brandDeep, 18)
        addView(FrameLayout(this@DashboardActivity).apply {
            background = UiTheme.shape(this@DashboardActivity, Color.argb(46, 255, 255, 255), UiTheme.RADIUS_CHIP)
            addView(IconView(this@DashboardActivity, Glyph.BOLT, Color.WHITE, 21),
                FrameLayout.LayoutParams(dp(21), dp(21), Gravity.CENTER))
        }, LinearLayout.LayoutParams(dp(38), dp(38)).apply { rightMargin = dp(12) })
        addView(stack().apply {
            addView(label(title, 16.5f, Color.WHITE, true).apply { typeface = UiTheme.serif() })
            addView(label(subtitle, 11.5f, Color.argb(220, 255, 255, 255)).apply { setPadding(0, dp(3), 0, 0) })
        }, LinearLayout.LayoutParams(0, -2, 1f))
        addView(IconView(this@DashboardActivity, Glyph.SHIELD, Color.argb(170, 255, 255, 255), 20),
            LinearLayout.LayoutParams(dp(20), dp(20)))
    }.also {
        it.layoutParams = LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(6) }
    }

    // ---------- Pages ----------
    // Two pages only: device management and the account/preferences page.
    private fun computersCard(): LinearLayout = card().apply {
        addView(heading("我的设备", "刷新", Glyph.DEVICE) { refreshDevices(true) })
        lastUpdated = label("正在读取设备状态…", 11.5f, UiTheme.muted, true).apply {
            setPadding(dp(10), dp(5), dp(10), dp(5))
            background = UiTheme.shape(this@DashboardActivity, UiTheme.surfaceSoft, 9, UiTheme.line)
        }
        addView(lastUpdated, LinearLayout.LayoutParams(-2, -2).apply { bottomMargin = dp(2) })
        devices = stack(); addView(devices)
        saved = stack(); addView(saved)
    }

    private fun codeCard(): LinearLayout = card().apply {
        addView(heroBand("快速连接", "用 9 位设备码连接另一台电脑"))
        device = input("9 位数字").apply {
            inputType = InputType.TYPE_CLASS_NUMBER
            keyListener=android.text.method.DigitsKeyListener.getInstance("0123456789 -")
            textSize = 17f
            letterSpacing = 0.08f
            typeface = android.graphics.Typeface.MONOSPACE
            var changing=false
            addTextChangedListener(object:android.text.TextWatcher {
                override fun beforeTextChanged(s:CharSequence?,start:Int,count:Int,after:Int) {}
                override fun onTextChanged(s:CharSequence?,start:Int,before:Int,count:Int) {}
                override fun afterTextChanged(value:android.text.Editable?) {
                    if(changing)return
                    val raw=value.toString();val digits=DeviceCode.clean(raw.take(selectionStart.coerceAtLeast(0))).length
                    val formatted=DeviceCode.format(raw)
                    if(raw!=formatted) { changing=true;setText(formatted);setSelection(DeviceCode.cursor(digits,formatted));changing=false }
                    // A complete device code moves straight on to the verification code.
                    if(DeviceCode.clean(formatted).length==9 && ::code.isInitialized && code.text.isEmpty())code.requestFocus()
                }
            })
        }
        code = input("6 位数字", true).apply {
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_VARIATION_PASSWORD
            textSize = 17f
            letterSpacing = 0.12f
            typeface = android.graphics.Typeface.MONOSPACE
        }
        val fields = LinearLayout(this@DashboardActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            isBaselineAligned = false
        }
        fields.addView(field("设备码", device), LinearLayout.LayoutParams(0, -2, 1.35f).apply { rightMargin = dp(7) })
        fields.addView(field("验证码", code), LinearLayout.LayoutParams(0, -2, 1f).apply { leftMargin = dp(7) })
        addView(fields)
        connectButton = button("立即连接", true) { resolve(device.text.toString().trim(), code.text.toString().trim()) }
        connectButton.layoutParams = LinearLayout.LayoutParams(-1, dp(52)).apply { topMargin = dp(12) }
        addView(connectButton)
        device.setOnFocusChangeListener { _, focused -> if (!focused && device.text.isNotEmpty() && DeviceCode.clean(device.text.toString()).length != 9) device.error = "请输入 9 位设备码" }
        code.setOnEditorActionListener { _, _, _ -> connectButton.performClick(); true }
        val actions = LinearLayout(this@DashboardActivity).apply { orientation = LinearLayout.HORIZONTAL }
        actions.addView(secondaryButton("扫码连接", Glyph.QR) { startActivityForResult(Intent(this@DashboardActivity, ScanActivity::class.java), 41) },
            LinearLayout.LayoutParams(0, dp(46), 1f).apply { topMargin = dp(9); rightMargin = dp(5) })
        actions.addView(secondaryButton("粘贴链接", Glyph.COPY) { paste() },
            LinearLayout.LayoutParams(0, dp(46), 1f).apply { topMargin = dp(9); leftMargin = dp(5) })
        addView(actions)
        remember = CheckBox(this@DashboardActivity).apply {
            minHeight=dp(46)
            isChecked = true
            text = "记住这台电脑，下次一键连接"
            setTextColor(UiTheme.inkSoft)
            textSize = 12.5f
            typeface = UiTheme.sans()
            buttonTintList = android.content.res.ColorStateList.valueOf(UiTheme.brand)
            setPadding(dp(2), 0, 0, 0)
        }
        addView(remember, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(2) })
        // Quality is chosen before connecting, so it sits here, not behind a collapsed panel.
        val qualityRow = LinearLayout(this@DashboardActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        qualityRow.addView(LinearLayout(this@DashboardActivity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(IconView(this@DashboardActivity, Glyph.SLIDERS, UiTheme.muted, 15),
                LinearLayout.LayoutParams(dp(15), dp(15)).apply { rightMargin = dp(7) })
            addView(label("画质", 12.5f, UiTheme.inkSoft, true))
        }, LinearLayout.LayoutParams(-2, -2).apply { rightMargin = dp(12) })
        quality = spinner(QualityTiers.dashboardLabels)
        qualityRow.addView(quality, LinearLayout.LayoutParams(0, dp(46), 1f))
        addView(qualityRow, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(8) })
        quality.setSelection(QualityTiers.index(savedQuality()))
        quality.onItemSelectedListener=object:AdapterView.OnItemSelectedListener {
            override fun onNothingSelected(parent:AdapterView<*>?) {}
            override fun onItemSelected(parent:AdapterView<*>?,view:View?,position:Int,id:Long) {
                getSharedPreferences("connection",MODE_PRIVATE).edit().putString("qualityValue",qualityValues[position]).apply()
            }
        }
        addView(hairline(), LinearLayout.LayoutParams(-1, maxOf(1, dp(1))).apply { topMargin = dp(14) })
        recent = stack()
        addView(recent)
        renderRecent()
    }

    private fun connectPage(): LinearLayout {
        val page = pageContainer()
        page.addView(homeLayout.connect(computersCard(), codeCard()))
        return page
    }

    private fun preferenceSpinner(title: String, items: Array<String>, key: String, note: String? = null, defaultIndex: Int = 0) = stack().apply {
        addView(label(title, 12.5f, UiTheme.inkSoft, true).apply { setPadding(0, dp(12), 0, dp(6)) })
        addView(spinner(items).apply {
            setSelection(getSharedPreferences("connection", MODE_PRIVATE).getInt(key, defaultIndex).coerceIn(0, items.size - 1))
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onNothingSelected(parent: AdapterView<*>?) {}
                override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) {
                    getSharedPreferences("connection", MODE_PRIVATE).edit().putInt(key, position).apply()
                }
            }
        })
        if (note != null) addView(label(note, 11.5f, UiTheme.muted).apply {
            setPadding(0, dp(5), 0, dp(2))
            setLineSpacing(dp(2).toFloat(), 1f)
        })
    }

    private fun managePage(): LinearLayout {
        val page = pageContainer()
        val local = card().apply {
            addView(heading("账号", glyph = Glyph.USER))
            addView(LinearLayout(this@DashboardActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(FrameLayout(this@DashboardActivity).apply {
                    background = UiTheme.gradient(this@DashboardActivity, Color.rgb(32, 144, 124), UiTheme.brandDeep, 26)
                    addView(IconView(this@DashboardActivity, Glyph.USER, Color.WHITE, 22),
                        FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER))
                }, LinearLayout.LayoutParams(dp(52), dp(52)).apply { rightMargin = dp(14) })
                localInfo = label("", 12f, UiTheme.muted).apply {
                    setLineSpacing(dp(3).toFloat(), 1f)
                }
                addView(localInfo, LinearLayout.LayoutParams(0, -2, 1f))
            })
            accountAction = button(if (profile.optString("token").isNotEmpty()) "退出登录" else "登录 / 注册") { showAccount() }
            addView(accountAction)
        }
        trusted=stack().apply { visibility=View.GONE };local.addView(trusted)
        val preferences = card().apply {
            addView(heading("操控与显示", glyph = Glyph.SLIDERS))
            addView(tipCard("Surface 直触模式", "在会话工具栏切换直触，适合触屏设备直接点按窗口。"))
            addView(preferenceSpinner("Win 键替代", WinSubstitute.labels, "winSubstitute", WinSubstitute.explanation))
            addView(preferenceSpinner("触控滚动方式", TouchpadScroll.Mode.values().map { it.label }.toTypedArray(), "scrollModeV2", defaultIndex = TouchpadScroll.Mode.SMOOTH.ordinal))
            addView(button("会话显示设置") { SessionDisplaySettings.show(this@DashboardActivity) })
            addView(label("全屏、旋转与画面铺满", 11f, UiTheme.muted).apply {
                gravity = Gravity.CENTER
                setPadding(0, dp(6), 0, 0)
            })
        }
        val about = card().apply {
            addView(heading("服务与支持", glyph = Glyph.SHIELD))
            addView(listRow(Glyph.SLIDERS, "服务器设置", "切换中转服务器与证书指纹") { settings() })
            addView(listRow(Glyph.UPLOAD, "上传日志", "把本次运行诊断发送给维护者") { uploadDiagnostics() })
            addView(listRow(Glyph.INFO, "使用帮助", "连接、手势与外设说明") {
                ThemedDialogs.showMessage(this@DashboardActivity, ThemedDialogs.Style.XUAN_PAPER, "使用帮助", ExperienceMessages.HELP, "知道了")
            })
            addView(listRow(Glyph.LOCK, "开源许可证", "内置组件与许可文本") {
                ThemedDialogs.showMessage(
                    this@DashboardActivity,
                    ThemedDialogs.Style.XUAN_PAPER,
                    "开源组件许可证",
                    assets.open("ZXing-LICENSE.txt").bufferedReader().use { it.readText() },
                    "关闭",
                    monospace = true
                )
            })
            addView(text("VeloDesk ${packageManager.getPackageInfo(packageName, 0).versionName} · 青绿远控", 11f, UiTheme.muted).apply {
                gravity = Gravity.CENTER
                setPadding(0, dp(10), 0, 0)
            })
        }
        page.addView(homeLayout.settings(listOf("账号" to local, "操控与显示" to preferences, "服务与支持" to about)))
        return page
    }

    private fun uploadDiagnostics() {
        if (!diagnosticUploadInProgress.compareAndSet(false, true)) return
        val config = profile.optJSONObject("config")
        val server = config?.optString("server").orEmpty()
        val pin = config?.optString("pin").orEmpty()
        Thread {
            val result = try {
                ManualDiagnosticUpload.uploadNow(applicationContext, server, pin,
                    deviceName = android.os.Build.MODEL)
            } catch (e: Exception) {
                ManualUploadResult(false, 0, e.message ?: "日志上传失败")
            }
            main.post { diagnosticUploadInProgress.set(false); if (!isDestroyed) Toast.makeText(this, result.message, Toast.LENGTH_LONG).show() }
        }.start()
    }

    private fun showPage(index: Int) {
        currentPage = index
        pages.forEachIndexed { i, page -> page.visibility = if (i == index) View.VISIBLE else View.GONE }
        val isTablet = homeLayout is TabletHomeLayout
        tabs.forEachIndexed { i, tab ->
            val active = i == index
            val ink = if (active) UiTheme.brandDeep else if (isTablet) UiTheme.inkSoft else UiTheme.muted
            tab.background = UiTheme.navItemBackground(this, active)
            tab.setTextColor(ink)
            tab.setTypeface(UiTheme.sans(bold = active))
            tab.setCompoundDrawablesRelativeWithIntrinsicBounds(
                GlyphDrawable(this, tabGlyphs.getOrElse(i) { Glyph.DEVICE }, ink, 18), null, null, null
            )
        }
    }

    private fun service() = DeviceService(profile.getJSONObject("config"))
    private fun work(finished: () -> Unit = {}, action: () -> Unit) {
        if(isDestroyed)return
        val source=actionSource;actionSource=null
        if(source!=null && !activeSources.add(source))return
        val original=(source as? Button)?.text
        source?.isEnabled=false;(source as? Button)?.text="正在处理…"
        pending++
        val local=feedback;local?.apply { visibility=View.VISIBLE;text="正在处理…";setTextColor(UiTheme.muted) }
        io.execute {
            var error:String?=null
            try { action() } catch(e:Exception) {
                android.util.Log.e("RDPPlus","DEVICE_ACTION exception=${e.javaClass.simpleName}")
                error=ExperienceMessages.error(e)
            } finally { runOnUiThread {
                pending--
                if(source!=null) { activeSources.remove(source);source.isEnabled=true;(source as? Button)?.text=original }
                if(!isDestroyed) {
                    if(error!=null) { local?.apply { text=error;visibility=View.VISIBLE;setTextColor(UiTheme.danger);expireFeedback(this) };showFeedback(error,true) }
                    else local?.apply { text="";visibility=View.GONE }
                    finished()
                }
            } }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.statusBarColor = UiTheme.bg
        window.navigationBarColor = UiTheme.bg
        store = DeviceAccount(this)
        homeLayout = when (layoutMode(resources.configuration.smallestScreenWidthDp)) {
            LayoutMode.PHONE -> PhoneHomeLayout(this)
            LayoutMode.TABLET -> TabletHomeLayout(this)
        }
        column = stack().apply { setBackgroundColor(UiTheme.bg) }

        val isTablet = homeLayout is TabletHomeLayout
        val brand = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(VeloDeskLogo(this@DashboardActivity, if (isTablet) 40 else 36),
                LinearLayout.LayoutParams(-2, -2))
            addView(stack().apply {
                addView(display("VeloDesk", if (isTablet) 18f else 17f))
                addView(label(if (isTablet) "设备管理 · 远程协助" else "青绿远控", 10.5f, UiTheme.muted).apply {
                    letterSpacing = 0.08f
                    setPadding(0, dp(3), 0, 0)
                })
            }, LinearLayout.LayoutParams(-2, -2).apply { leftMargin = dp(10) })
        }

        account = Button(this).apply {
            text = "登录 / 注册"
            isAllCaps = false
            textSize = if (isTablet) 12.5f else 12f
            typeface = UiTheme.sans(bold = true)
            minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
            stateListAnimator = null
            elevation = 0f
            gravity = (if (isTablet) Gravity.START else Gravity.CENTER) or Gravity.CENTER_VERTICAL
            setPadding(dp(12), 0, dp(14), 0)
            setCompoundDrawablesRelativeWithIntrinsicBounds(
                GlyphDrawable(this@DashboardActivity, Glyph.USER, UiTheme.brandDeep, 15), null, null, null
            )
            compoundDrawablePadding = dp(6)
            background = UiTheme.pressable(this@DashboardActivity, UiTheme.surface, UiTheme.soft, UiTheme.RADIUS_CHIP, UiTheme.line)
            setTextColor(UiTheme.inkSoft)
            setOnClickListener { if (isEnabled) { actionSource=this;feedbackAt(this);showAccount() } }
        }

        // Two-tab navigation: devices first, account/preferences second.
        listOf("设备", "我的").forEachIndexed { i, name ->
            val tab = Button(this).apply {
                text = name
                isAllCaps = false
                textSize = if (isTablet) 14f else 13f
                typeface = UiTheme.sans(bold = true)
                gravity = (if (isTablet) Gravity.START else Gravity.CENTER) or Gravity.CENTER_VERTICAL
                setPadding(if (isTablet) dp(16) else dp(10), 0, if (isTablet) dp(16) else dp(10), 0)
                setCompoundDrawablesRelativeWithIntrinsicBounds(
                    GlyphDrawable(this@DashboardActivity, tabGlyphs[i], UiTheme.muted, 18), null, null, null
                )
                compoundDrawablePadding = dp(8)
                minWidth = 0
                minimumWidth = 0
                minHeight = 0
                minimumHeight = 0
                stateListAnimator = null
                elevation = 0f
                setOnClickListener { showPage(i) }
            }
            tabs.add(tab)
        }

        progress = ProgressBar(this).apply {
            visibility = View.GONE
            indeterminateTintList = android.content.res.ColorStateList.valueOf(UiTheme.brand)
        }
        column.addView(progress, LinearLayout.LayoutParams(dp(26), dp(26)).apply {
            gravity = Gravity.CENTER_HORIZONTAL
            topMargin = dp(10)
        })

        pages.add(connectPage()); pages.add(managePage())
        pages.forEach { column.addView(it) }

        status = text("", 12f, UiTheme.muted).apply {
            gravity = Gravity.CENTER_VERTICAL
            visibility = View.VISIBLE
            text = "设备状态 · 正在读取"
            typeface = UiTheme.sans(bold = true)
            background = UiTheme.shape(this@DashboardActivity, UiTheme.surface, 11, UiTheme.line)
            setPadding(dp(12), dp(6), dp(12), dp(6))
            setOnClickListener { refreshDevices(true) }
        }
        // HomeLayout keeps the banner parameter for source compatibility; the new shell is banner-free.
        val shell = homeLayout.shell(brand, account, tabs, status, View(this), column)
        shell.setOnApplyWindowInsetsListener { view, insets ->
            if (android.os.Build.VERSION.SDK_INT >= 30) { val bars = insets.getInsets(android.view.WindowInsets.Type.systemBars()); view.setPadding(bars.left, bars.top, bars.right, bars.bottom) }
            else { @Suppress("DEPRECATION") view.setPadding(insets.systemWindowInsetLeft, insets.systemWindowInsetTop, insets.systemWindowInsetRight, insets.systemWindowInsetBottom) }
            insets
        }
        setContentView(shell)
        device.setText(savedInstanceState?.getString("device").orEmpty());code.setText(savedInstanceState?.getString("code").orEmpty())
        if(savedInstanceState!=null)quality.setSelection(savedInstanceState.getInt("quality"))
        showPage((savedInstanceState?.getInt("page") ?: intent.getIntExtra("page", 0)).coerceIn(0, pages.size - 1))
        try {
            profile = store.read()
            profileReady = true
            refreshProfile()
        } catch (error: AccountStorageException) {
            ThemedDialogs.showMessage(this, ThemedDialogs.Style.INK_JADE, "无法读取本机账号",
                ExperienceMessages.error(error), positiveText = "重试", onPositive = { recreate() },
                neutralText = "退出", onNeutral = { finish() }).setCancelable(false)
        }
    }

    private fun refreshProfile() {
        renderRecent()
        account.text = profile.optString("username").takeIf { profile.optString("token").isNotEmpty() } ?: "登录 / 注册"
        if (::accountAction.isInitialized) accountAction.text = if (profile.optString("token").isNotEmpty()) "退出登录" else "登录 / 注册"
        remember.tooltipText=TrustedDevices.REMEMBER
        val rows=mutableListOf<Pair<DashboardUpdates.Row,()->View>>()
        val items = profile.optJSONArray("saved") ?: JSONArray()
        val ownedIds = (0 until deviceItems.length()).map { deviceItems.getJSONObject(it).getString("id") }.toSet()
        for (i in 0 until items.length()) {
            val s = items.getJSONObject(i)
            // A remembered computer that is also on the account is listed once, under the account.
            if (s.getString("id") in ownedIds) continue
            val meta=savedStates[s.getString("grant")]
            val owned=(0 until deviceItems.length()).map { deviceItems.getJSONObject(it) }.firstOrNull { it.getString("id")==s.getString("id") }
            val online=owned?.getBoolean("online") ?: meta?.getBoolean("online")
            val local=s.getString("id")==profile.optString("device") && profile.optString("device").isNotEmpty()
            val expired=meta!=null && meta.getLong("expires")<=System.currentTimeMillis()/1000
            val description=when { local->"本机";expired->"授权已过期";online==true->"● 在线";online==false->"○ 离线";else->"在线状态未获取" }
            rows.add(DashboardUpdates.Row(s.getString("grant"),s.toString()+description+savedFailures[s.getString("grant")]) to {
            val row = rowCard(s.getString("name"), description+" · "+DeviceCode.format(s.getString("id")), if(online==true&&!expired)UiTheme.success else UiTheme.muted)
            row.addView(rowButton("连接", true) {
                work {
                    try {
                        val grantId = s.getString("grant")
                        val admission = SessionAdmission.remembered(profile, grantId)
                        recordRecent(admission.device, admission.name)
                        launch(admission.link, admission.ticket, admission.ice, grantId = grantId)
                    } catch(e:DeviceServiceException) {
                        if(!ExperienceMessages.expired(e))throw e
                        runOnUiThread { expiredGrant(s) }
                    }
                }
            }.apply {
                isEnabled=online==true&&!local&&!expired
                tooltipText=when { local->"这是本机";expired->"授权已过期，请重新输入验证码";online==false->"设备离线，无法连接";online==null->savedFailures[s.getString("grant")] ?: "正在读取真实在线状态";else->"连接" }
            })
            row.addView(rowButton("⋯", false) { savedActions(s) }.apply { contentDescription = "管理 ${s.getString("name")}" })
            row })
        }
        val loggedIn = profile.optString("token").isNotEmpty()
        if(rows.isEmpty() && deviceItems.length()==0)rows.add(DashboardUpdates.Row("empty","saved$loggedIn") to { stack().apply {
            addView(empty(if (loggedIn) "还没有电脑。在自己的电脑上登录同一账号并开启远程协助，它会出现在这里；也可以用右边的设备码连接，勾选“记住这台电脑”后下次一键连接。"
                else "登录账号后，自己的电脑会自动出现在这里，点一下就能连接。"))
            if (!loggedIn) addView(button("登录账号", true) { showAccount() })
        } })
        displayRows(saved,rows)
        renderLocal()
    }

    private fun removeSaved(grant:String) {
        val items=profile.optJSONArray("saved") ?: JSONArray();val kept=JSONArray()
        for(i in 0 until items.length())if(items.getJSONObject(i).getString("grant")!=grant)kept.put(items.getJSONObject(i))
        profile.put("saved",kept);store.save(profile);runOnUiThread { refreshProfile() }
    }
    private fun recentKey(): String? = if(profile.has("config"))"recent:${profile.getJSONObject("config").getString("server")}" else null
    private fun renderRecent() {
        if(!::recent.isInitialized)return
        val rows=mutableListOf<Pair<DashboardUpdates.Row,()->View>>()
        val key=recentKey();if(key==null) { displayRows(recent,emptyList());return }
        val items=JSONArray(getSharedPreferences("connection",MODE_PRIVATE).getString(key,"[]"))
        if(items.length()==0) { displayRows(recent,emptyList());return }
        rows.add(DashboardUpdates.Row("heading","recent") to { heading("最近连接", "清空") { clearRecent() } })
        for(i in 0 until items.length()) {
            val item=items.getJSONObject(i)
            rows.add(DashboardUpdates.Row("recent:${item.getString("id")}",item.toString()) to {
                rowCard(item.getString("name"), DeviceCode.format(item.getString("id")), UiTheme.muted).apply {
                    addView(rowButton("连接", false) {
                        device.setText(item.getString("id")); code.setText(""); code.requestFocus()
                    })
                    addView(rowButton("✕", false) { removeRecent(item.getString("id")) }.apply { contentDescription = "删除最近连接" })
                }
            })

        }
        displayRows(recent,rows)
    }
    private fun clearRecent() {
        recentKey()?.let { getSharedPreferences("connection", MODE_PRIVATE).edit().remove(it).apply() }
        renderRecent()
    }
    private fun removeRecent(id: String) {
        val key = recentKey() ?: return
        val old = JSONArray(getSharedPreferences("connection", MODE_PRIVATE).getString(key, "[]"))
        val kept = JSONArray()
        for (i in 0 until old.length()) if (old.getJSONObject(i).optString("id") != id) kept.put(old.getJSONObject(i))
        getSharedPreferences("connection", MODE_PRIVATE).edit().putString(key, kept.toString()).apply()
        renderRecent()
    }
    private fun recordRecent(id:String,name:String) {
        val key=recentKey() ?: error("服务器尚未配置")
        val preferences=getSharedPreferences("connection",MODE_PRIVATE)
        val old=JSONArray(preferences.getString(key,"[]"));val items=JSONArray()
        items.put(JSONObject().put("id",id).put("name",name).put("time",System.currentTimeMillis()))
        for(i in 0 until old.length())if(old.getJSONObject(i).getString("id")!=id && items.length()<3)items.put(old.getJSONObject(i))
        preferences.edit().putString(key,items.toString()).apply()
        runOnUiThread { renderRecent() }
    }
    private fun expiredGrant(savedDevice:JSONObject) {
        if(isDestroyed)return
        showPage(0);device.setText(savedDevice.getString("id"));code.setText("");code.requestFocus()
        ThemedDialogs.showMessage(
            this,
            ThemedDialogs.Style.XUAN_PAPER,
            "授权已过期",
            "授权已过期，请重新输入验证码连接。设备码已填好。是否从常用设备列表移除这条过期记录？",
            positiveText = "从列表移除",
            onPositive = { work { removeSaved(savedDevice.getString("grant")) } },
            negativeText = "保留记录",
            dangerPositive = true
        )
    }
    private fun savedActions(savedDevice:JSONObject) {
        work {
            val supported=try { service().call("grant-capabilities").getBoolean("holderRevoke") }
                catch(e:DeviceServiceException) { if(e.status!=404 || !e.detail.contains("未知操作"))throw e;false }
            runOnUiThread {
                if(isDestroyed)return@runOnUiThread
                val meta=savedStates[savedDevice.getString("grant")]
                val details=if(meta==null)"上次连接：未获取\n剩余有效期：未获取" else ExperienceMessages.grantDetails("",meta.getLong("lastConnected"),meta.getLong("expires"),System.currentTimeMillis()/1000)
                val box=stack().apply {
                    addView(text(savedDevice.getString("name"),18f));addView(text(details))
                    addView(button("删除记录") { work { removeSaved(savedDevice.getString("grant")) } })
                    if(supported)addView(button("撤销授权") {
                        ThemedDialogs.showMessage(
                            this@DashboardActivity,
                            ThemedDialogs.Style.XUAN_PAPER,
                            "撤销授权？",
                            "这条服务端授权将立即失效，当前共享连接会停止。",
                            positiveText = "撤销授权",
                            onPositive = {
                                work {
                                    service().call("grant-revoke",JSONObject().put("grant",savedDevice.getString("grant")).put("grantToken",savedDevice.getString("grantToken")))
                                    removeSaved(savedDevice.getString("grant"))
                                }
                            },
                            negativeText = "取消",
                            dangerPositive = true
                        )
                    })
                }
                ThemedDialogs.showCustom(
                    this,
                    ThemedDialogs.Style.XUAN_PAPER,
                    "管理常用设备",
                    box,
                    listOf(ThemedDialogs.DialogAction("完成", primary = true))
                )
            }
        }
    }

    private fun copyDeviceCode(id: String) {
        val clipboard = getSystemService(CLIPBOARD_SERVICE) as android.content.ClipboardManager
        clipboard.setPrimaryClip(android.content.ClipData.newPlainText("设备码", DeviceCode.format(id)))
        Toast.makeText(this, "设备码已复制", Toast.LENGTH_SHORT).show()
    }

    private fun removeOwnedLocally(id: String) {
        val kept = JSONArray()
        for (i in 0 until deviceItems.length()) {
            val item = deviceItems.getJSONObject(i)
            if (item.optString("id") != id) kept.put(item)
        }
        deviceItems = kept
        renderDevices()
    }

    /** UU-style management sheet for every account-owned device, including rows without a grant. */
    private fun ownedActions(ownedDevice: JSONObject) {
        val id = ownedDevice.getString("id")
        val remembered = (0 until (profile.optJSONArray("saved")?.length() ?: 0))
            .map { profile.getJSONArray("saved").getJSONObject(it) }
            .firstOrNull { it.optString("id") == id }
        val box = stack().apply {
            addView(text(ownedDevice.optString("name", "未命名设备"), 18f, UiTheme.ink))
            addView(text("设备码：${DeviceCode.format(id)}", 13f, UiTheme.muted))
        }
        val actions = mutableListOf<ThemedDialogs.DialogAction>()
        actions += ThemedDialogs.DialogAction("取消")
        actions += ThemedDialogs.DialogAction("重命名设备", dismissAfter = false) {
            val name = input("新的设备名称").apply { setText(ownedDevice.optString("name")) }
            ThemedDialogs.showCustom(this, ThemedDialogs.Style.XUAN_PAPER, "重命名设备", name,
                listOf(
                    ThemedDialogs.DialogAction("取消"),
                    ThemedDialogs.DialogAction("保存", primary = true) {
                        val value = name.text.toString().trim()
                        if (value.isEmpty()) name.error = "请输入设备名称"
                        else work {
                            service().call("rename-device", JSONObject().put("device", id).put("name", value), profile.getString("token"))
                            runOnUiThread { refreshDevices(true) }
                        }
                    }
                ))
        }
        actions += ThemedDialogs.DialogAction("复制设备码") { copyDeviceCode(id) }
        actions += ThemedDialogs.DialogAction("删除设备", danger = true) {
            ThemedDialogs.showMessage(this, ThemedDialogs.Style.XUAN_PAPER, "删除设备？",
                "将从账号中删除“${ownedDevice.optString("name")}”，此操作会清除历史登录设备记录。",
                positiveText = "删除设备", dangerPositive = true,
                onPositive = {
                    // Remove from the visible list before the network round trip so the action feels immediate.
                    val priorItems = deviceItems
                    removeOwnedLocally(id)
                    work {
                        try {
                            service().call("delete-device", JSONObject().put("device", id), profile.getString("token"))
                        } catch (e: Exception) {
                            runOnUiThread {
                                deviceItems = priorItems
                                renderDevices()
                                refreshDevices(true)
                            }
                            throw e
                        }
                        runOnUiThread { refreshDevices(true) }
                    }
                }, negativeText = "取消")
        }
        if (remembered != null) {
            actions += ThemedDialogs.DialogAction("删除本地记住记录") { work { removeSaved(remembered.getString("grant")) } }
            actions += ThemedDialogs.DialogAction("撤销免密授权", danger = true) {
                ThemedDialogs.showMessage(this, ThemedDialogs.Style.XUAN_PAPER, "撤销免密授权？",
                    "撤销后这台电脑将再次要求验证码。", positiveText = "撤销授权", dangerPositive = true,
                    onPositive = {
                        work {
                            service().call("grant-revoke", JSONObject().put("grant", remembered.getString("grant")).put("grantToken", remembered.getString("grantToken")))
                            removeSaved(remembered.getString("grant"))
                        }
                    }, negativeText = "取消")
            }
        }
        ThemedDialogs.showCustom(this, ThemedDialogs.Style.XUAN_PAPER, "管理设备", box, actions)
    }

    private fun showAccount() {
        if (profile.optString("token").isNotEmpty()) {
            ThemedDialogs.showList(
                this,
                ThemedDialogs.Style.XUAN_PAPER,
                profile.optString("username"),
                listOf(ThemedDialogs.ListItem("退出登录", "清除本机账号凭据，常用设备保留") {
                    work {
                        try {
                            service().call("logout", token = profile.optString("token"))
                        } catch (e: Exception) {
                            android.util.Log.w("RDPPlus", "logout request failed; clearing local credentials", e)
                        } finally {
                            profile.remove("token"); profile.remove("vault"); store.save(profile)
                            runOnUiThread { refreshProfile(); refreshDevices() }
                        }
                    }
                }),
                subtitle = "已登录账号"
            )
            return
        }
        val box = stack()
        val user = input("账号（3–40 位字母或数字）")
        val password = input("密码（至少 10 位）", true)
        box.addView(user); box.addView(password)
        val spinner = ProgressBar(this).apply { visibility = View.GONE }
        box.addView(spinner, LinearLayout.LayoutParams(dp(30), dp(30)).apply { gravity = Gravity.CENTER_HORIZONTAL; topMargin = dp(6) })
        val hint = text("")
        box.addView(hint)
        lateinit var dialog: android.app.Dialog
        lateinit var buttons: List<Button>
        fun submit(register: Boolean) {
            if (authBusy) return
            val name = user.text.toString().trim()
            val pass = password.text.toString()
            if (!name.matches(Regex("[A-Za-z0-9_.-]{3,40}"))) { user.error = "账号为 3–40 位字母、数字"; return }
            if (pass.length !in 10..256) { password.error = "密码需要 10–256 位"; return }
            authBusy = true; spinner.visibility = View.VISIBLE; hint.text = if (register) "正在注册…" else "正在登录…"
            dialog.setCancelable(false); user.isEnabled = false; password.isEnabled = false
            buttons.forEach { it.isEnabled = false }
            actionSource = buttons[if (register) 1 else 2]
            work(finished = {
                authBusy = false; spinner.visibility = View.GONE; hint.text = status.text
                if (dialog.isShowing) {
                    dialog.setCancelable(true); user.isEnabled = true; password.isEnabled = true
                    buttons.forEach { it.isEnabled = true }
                }
            }) {
                val salt = if (register) DeviceCrypto.salt() else service().call("salt", JSONObject().put("username", name)).getString("salt")
                val keys = DeviceCrypto.accountKeys(pass, salt)
                val result = service().call(if (register) "register" else "login", JSONObject().put("username", name).put("password", keys.first).put("salt", salt))
                profile.put("token", result.getString("token")).put("username", result.getString("username")).put("vault", keys.second)
                store.save(profile)
                runOnUiThread { dialog.dismiss(); refreshProfile(); refreshDevices() }
            }
        }
        val pair = ThemedDialogs.showCustom(
            this,
            ThemedDialogs.Style.XUAN_PAPER,
            "登录 / 注册",
            box,
            listOf(
                ThemedDialogs.DialogAction("取消"),
                ThemedDialogs.DialogAction("注册", dismissAfter = false) { submit(true) },
                ThemedDialogs.DialogAction("登录", primary = true, dismissAfter = false) { submit(false) }
            ),
            subtitle = "跨网络共享与同步名下电脑"
        )
        dialog = pair.first
        buttons = pair.second
    }

    private fun refreshDevices(userInitiated:Boolean=false) {
        if(refreshing || isDestroyed || !foreground)return
        val source=if(userInitiated)actionSource else null
        if(userInitiated)actionSource=null
        val sourceText=(source as? Button)?.text
        source?.isEnabled=false;(source as? Button)?.text="读取中…"
        refreshing=true;lastRefresh=android.os.SystemClock.elapsedRealtime()
        val current=JSONObject(profile.toString())
        io.execute {
            try {
                val api=if(current.has("config"))DeviceService(current.getJSONObject("config"))else null
                val token=current.optString("token")
                val all=if(token.isNotEmpty())api!!.call("devices",token=token).getJSONArray("devices")else JSONArray()
                val metadata=linkedMapOf<String,JSONObject>();val failures=linkedMapOf<String,String>()
                val entries=current.optJSONArray("saved") ?: JSONArray()
                for(i in 0 until entries.length()) {
                    val item=entries.getJSONObject(i)
                    try { metadata[item.getString("grant")]=api!!.call("grant-status",JSONObject().put("grant",item.getString("grant")).put("grantToken",item.getString("grantToken"))) }
                    catch(e:DeviceServiceException) { failures[item.getString("grant")]=ExperienceMessages.error(e) }
                }
                val grants=if(token.isNotEmpty() && current.optString("device").isNotEmpty())api!!.call("grants",JSONObject().put("device",current.getString("device")),token).getJSONArray("grants")else JSONArray()
                runOnUiThread {
                    if(!isDestroyed && profile.optString("token")==token) {
                        deviceFailure=null;deviceItems=all;trustedItems=grants
                        savedStates.clear();savedStates.putAll(metadata);savedFailures.clear();savedFailures.putAll(failures)
                        renderDevices();refreshProfile();renderTrusted()
                    }
                }
            } catch(e:Exception) {
                val reason=ExperienceMessages.error(e)
                runOnUiThread { if(!isDestroyed && deviceFailure!=reason) { deviceFailure=reason;renderDevices() } }
            } finally { runOnUiThread { refreshing=false;source?.isEnabled=true;(source as? Button)?.text=sourceText } }
        }
    }
    private fun renderDevices() {
        val rows=mutableListOf<Pair<DashboardUpdates.Row,()->View>>()
        deviceFailure?.let { reason->rows.add(DashboardUpdates.Row("error",reason) to { stack().apply { addView(text(reason,13f,UiTheme.danger));addView(button("重试") { refreshDevices(true) }) } }) }
        val local=profile.optString("device")
        val remembered=(0 until (profile.optJSONArray("saved")?.length() ?: 0)).map { profile.getJSONArray("saved").getJSONObject(it) }
        var count=0
        // Online computers first, then by name; this computer itself is not a target.
        val ordered=(0 until deviceItems.length()).map { deviceItems.getJSONObject(it) }
            .filter { local.isEmpty() || it.getString("id")!=local }
            .sortedWith(compareBy({ !it.getBoolean("online") }, { it.getString("name") }))
        for(d in ordered) {
            val online=d.getBoolean("online")
            if(online)count++
            rows.add(DashboardUpdates.Row(d.getString("id"),d.getString("name")+online) to {
            val row=rowCard(d.getString("name"),(if(online)"● 在线" else "○ 离线")+" · "+DeviceCode.format(d.getString("id")),if(online)UiTheme.success else UiTheme.muted)
            row.addView(rowButton("连接",true) { connectOwned(d) }.apply { isEnabled=online;tooltipText=if(online)"连接" else "电脑离线：请确认它已开机并开启远程协助" })
            row.addView(rowButton("⋯",false) { ownedActions(d) }.apply { contentDescription="管理 ${d.getString("name")}" })
            row })
        }
        lastUpdated.text=when {
            deviceFailure!=null -> "刷新失败，可重试"
            profile.optString("token").isEmpty() -> "未登录：只显示记住的电脑"
            count==0 -> "暂无在线电脑"
            else -> "$count 台在线"
        }
        status.text = when {
            deviceFailure != null -> "设备状态 · 刷新失败（点击重试）"
            profile.optString("token").isEmpty() -> "设备状态 · 未登录"
            else -> "设备状态 · $count 台在线"
        }
        status.setTextColor(if (deviceFailure != null) UiTheme.danger else if (count > 0) UiTheme.success else UiTheme.muted)
        when {
            deviceFailure!=null -> {
                lastUpdated.background=UiTheme.shape(this,UiTheme.dangerSoft,10)
                lastUpdated.setTextColor(UiTheme.danger)
            }
            count>0 -> {
                lastUpdated.background=UiTheme.shape(this,UiTheme.successSoft,10)
                lastUpdated.setTextColor(UiTheme.success)
            }
            else -> {
                lastUpdated.background=UiTheme.shape(this,UiTheme.surfaceSoft,10,UiTheme.line)
                lastUpdated.setTextColor(UiTheme.muted)
            }
        }
        displayRows(devices,rows)
        refreshProfile()
    }
    private fun connectOwned(d:JSONObject) {
        work {
            val admission = SessionAdmission.owner(profile, d.getString("id"), d.optLong("revision", 0L))
            recordRecent(admission.device, admission.name.ifEmpty { d.optString("name") })
            launch(admission.link, admission.ticket, admission.ice, admission.device)
        }
    }
    private fun renderLocal() {
        if(!::localInfo.isInitialized)return
        val server=if(profile.has("config"))profile.getJSONObject("config").getString("server")else "尚未配置"
        val loggedIn = profile.optString("token").isNotEmpty()
        val value="${profile.optString("username").ifEmpty { "点击登录 / 注册" }}\n服务器：$server\n状态：${if (loggedIn) "已连接" else "未登录"}"
        if(localInfo.text.toString()!=value)localInfo.text=value
    }
    override fun onStart() { super.onStart();if (!profileReady) return;foreground=true;refreshDevices();main.post(refreshTick) }
    override fun onStop() { foreground=false;main.removeCallbacks(refreshTick);super.onStop() }
    private fun renderTrusted() {
        val now=System.currentTimeMillis()/1000
        val items=(0 until trustedItems.length()).map { val g=trustedItems.getJSONObject(it);TrustedDevices.Grant(g.getString("id"),g.getString("name"),g.optString("kind"),g.getLong("expires"),g.optLong("lastConnected")) }
        val valid=TrustedDevices.valid(items,now)
        trusted.visibility=if(valid.isEmpty())View.GONE else View.VISIBLE
        val rows=mutableListOf<Pair<DashboardUpdates.Row,()->View>>()
        if(valid.isNotEmpty()) {
            rows.add(DashboardUpdates.Row("heading","trusted") to { stack().apply {addView(heading("信任的设备"));addView(text(TrustedDevices.NOTICE,12f,UiTheme.muted))} })
            val format=java.text.SimpleDateFormat("yyyy-MM-dd HH:mm",java.util.Locale.CHINA)
            for(g in valid) {
                val details="授权时间：${format.format(java.util.Date(g.authorizedAt*1000))}\n"+ExperienceMessages.grantDetails(g.kind,g.lastConnected,g.expires,now)
                rows.add(DashboardUpdates.Row(g.id,g.name+details) to { rowCard(g.name.ifEmpty {g.kind},details,UiTheme.muted).apply {
                    addView(rowButton("撤销",false) { confirmTrustedRevoke(g.id,false) })
                } })
            }
            if(valid.size>1)rows.add(DashboardUpdates.Row("all","all") to { button("全部撤销") { confirmTrustedRevoke("",true) } })
        }
        displayRows(trusted,rows)
    }
    private fun confirmTrustedRevoke(id:String,all:Boolean) {
        ThemedDialogs.showMessage(
            this,
            ThemedDialogs.Style.XUAN_PAPER,
            if (all) "撤销全部信任？" else "撤销此设备的信任？",
            "撤销后需要重新输入验证码，当前共享连接会停止。",
            positiveText = "撤销信任",
            onPositive = {
                work {
                    service().call(if(all)"revoke-all"else "revoke",JSONObject().put("device",profile.getString("device")).put("grant",id),profile.getString("token"))
                    runOnUiThread { refreshDevices() }
                }
            },
            negativeText = "取消",
            dangerPositive = true
        )
    }

    private fun resolve(rawDevice:String,rawCode:String) {
        val id=DeviceCode.clean(rawDevice);val verification=rawCode.filter {it in '0'..'9'}
        if(id.length!=9) { device.error="请输入 9 位设备码";return }
        if(verification.length!=6) { code.error="请输入 6 位验证码";return }
        val save=remember.isChecked
        work {
            val out=service().call("resolve",JSONObject().put("device",id).put("code",verification).put("remember",save).put("name",android.os.Build.MODEL).put("kind","android"),profile.optString("token"))
            val link=DeviceCrypto.open(DeviceCrypto.guestKey(verification,out.getString("salt")),out.getString("box"))
            if(save) {
                val old=profile.optJSONArray("saved") ?: JSONArray();val items=JSONArray()
                for(i in 0 until old.length())if(old.getJSONObject(i).getString("id")!=id)items.put(old.getJSONObject(i))
                items.put(JSONObject().put("id",id).put("name",out.getString("name")).put("grant",out.getString("grant")).put("grantToken",out.getString("grantToken")).put("grantKey",out.getString("grantKey")))
                profile.put("saved",items);store.save(profile)
            }
            recordRecent(id, out.getString("name"))
            launch(link, out.optString("accessTicket"), Pairing.Ice.fromJson(out.opt("ice")),
                grantId = if (save) out.getString("grant") else null, guestDevice = if (save) null else id)
        }
    }
    private fun launch(link:String, accessTicket:String = "", ice:Pairing.Ice? = null, ownerDevice: String? = null,
                       grantId: String? = null, guestDevice: String? = null) {
        Pairing(link) // Validate the existing pinned transport before opening a viewer.
        runOnUiThread {
            if(!isDestroyed) {
                val intent=Intent(this,MainActivity::class.java).putExtra("pairing",link)
                    .putExtra("quality",qualityValues[quality.selectedItemPosition])
                    .putExtra("accessTicket",accessTicket)
                ownerDevice?.let { intent.putExtra("ownerDevice", it) }
                grantId?.let { intent.putExtra("grantId", it) }
                guestDevice?.let { intent.putExtra("guestDevice", it) }
                ice?.let { value -> intent.putExtra("ice", JSONObject().apply {
                    put("urls", org.json.JSONArray(value.urls)); put("username",value.username); put("password",value.password); put("rdptRelay",org.json.JSONArray(value.rdptRelay))
                }.toString()) }
                if (guestDevice != null) {
                    code.setText("")
                    startActivityForResult(intent, 42)
                } else startActivity(intent)
            }
        }
    }
    private fun paste() {
        val clipboard=getSystemService(CLIPBOARD_SERVICE) as android.content.ClipboardManager
        val clip=clipboard.primaryClip
        if(clip==null || clip.itemCount==0) { showFeedback("剪贴板中没有连接链接");return }
        acceptLink(clip.getItemAt(0).coerceToText(this).toString())
    }
    private fun acceptLink(link:String) {
        try {
            val target=DashboardLinks.parse(link)
            val config=JSONObject().put("server",target.server).put("pin",target.pin)
            fun apply() {
                applyServer(config);store.save(profile);refreshProfile();showPage(0)
                if(target.device!=null) { device.setText(target.device);code.setText(target.code);actionSource=connectButton;resolve(target.device,target.code!!) }
                else launch(link.trim())
            }
            val old=profile.optJSONObject("config")
            if(ServerChange.changed(old?.optString("server"),old?.optString("pin"),target.server,target.pin))
                ThemedDialogs.showMessage(
                    this,
                    ThemedDialogs.Style.XUAN_PAPER,
                    "切换服务器？",
                    ServerChange.warning(profile.optJSONArray("saved")?.length() ?: 0),
                    positiveText = "继续切换",
                    onPositive = { apply() },
                    negativeText = "取消",
                    dangerPositive = true
                )
            else apply()
        } catch(e:Exception) { showFeedback(ExperienceMessages.error(e)) }
    }

    private fun settings() {
        val box = stack()
        val server = input("HTTPS 地址")
        val pin = input("证书 SHA-256 指纹")
        server.setText(profile.optJSONObject("config")?.optString("server"))
        pin.setText(profile.optJSONObject("config")?.optString("pin"))
        box.addView(server); box.addView(pin)
        ThemedDialogs.showCustom(
            this,
            ThemedDialogs.Style.XUAN_PAPER,
            "服务器设置",
            box,
            listOf(
                ThemedDialogs.DialogAction("取消"),
                ThemedDialogs.DialogAction("保存", primary = true) {
                    val config = JSONObject().put("server", server.text.toString().trim()).put("pin", pin.text.toString().trim())
                    val old = profile.optJSONObject("config")
                    val apply = { work { DeviceService(config); applyServer(config); store.save(profile); runOnUiThread { refreshProfile(); refreshDevices() } } }
                    if (ServerChange.changed(old?.optString("server"), old?.optString("pin"), config.getString("server"), config.getString("pin")))
                        ThemedDialogs.showMessage(
                            this,
                            ThemedDialogs.Style.XUAN_PAPER,
                            "切换服务器？",
                            ServerChange.warning(profile.optJSONArray("saved")?.length() ?: 0),
                            positiveText = "确认切换",
                            onPositive = { apply() },
                            negativeText = "取消",
                            dangerPositive = true
                        )
                    else apply()
                }
            )
        )
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == 42 && resultCode == RESULT_FIRST_USER && data != null) {
            showPage(0)
            device.setText(data.getStringExtra("guestDevice"))
            qualityValues.indexOf(data.getStringExtra("quality").orEmpty()).takeIf { it >= 0 }?.let { quality.setSelection(it) }
            code.setText("")
            code.requestFocus()
            showFeedback("请在电脑端获取新的验证码后连接", true)
        }
        if (requestCode == 41 && resultCode == RESULT_OK) data?.getStringExtra("link")?.let { acceptLink(it) }
        if(requestCode==41 && resultCode==RESULT_FIRST_USER) { showPage(0);device.requestFocus() }
    }

    private fun applyServer(config:JSONObject) {
        val old=profile.optJSONObject("config")
        if(ServerChange.changed(old?.optString("server"),old?.optString("pin"),config.getString("server"),config.getString("pin")))
            listOf("token","vault","username","saved").forEach { profile.remove(it) }
        profile.put("config",config)
    }
    override fun onSaveInstanceState(out:Bundle) {
        out.putString("device",device.text.toString());out.putString("code",code.text.toString());out.putInt("quality",quality.selectedItemPosition);out.putInt("page",currentPage)
        super.onSaveInstanceState(out)
    }
    override fun onDestroy() { main.removeCallbacksAndMessages(null);io.shutdown(); super.onDestroy() }
}
