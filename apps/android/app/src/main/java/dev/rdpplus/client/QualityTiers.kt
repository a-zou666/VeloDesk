package dev.rdpplus.client

internal object QualityTiers {
    const val DEFAULT = GeneratedQualityTiers.DEFAULT

    /** Only expose presets that this viewer can request in RemoteSession.connect. */
    val supportedValues = setOf("saver", "balanced", "smooth", "clear", "clear60", "fast", "ultra", "clear120")
    private val selectable = GeneratedQualityTiers.values.indices.filter { GeneratedQualityTiers.values[it] in supportedValues }
    val values = selectable.map { GeneratedQualityTiers.values[it] }.toTypedArray()
    // A selected tier is the host's requested ceiling. RDPT can encode below it
    // when the path is congested, so avoid presenting this preference as the
    // resolution or frame rate currently being delivered.
    val dashboardLabels = selectable.map { "画质上限 · ${GeneratedQualityTiers.labels[it]}" }.toTypedArray()
    val sessionLabels = dashboardLabels
    /** Tier order up to 0.3.29, when the dashboard stored a list position instead of a value. */
    private val oldOrder = arrayOf("smooth", "fast", "ultra", "clear120", "saver")

    /** A selectable tier for any stored or received value; retired tiers map onto their replacement. */
    fun current(value: String?): String {
        val mapped = GeneratedQualityTiers.legacy[value] ?: value
        return if (mapped != null && mapped in values) mapped else DEFAULT
    }
    fun index(value: String?): Int = values.indexOf(current(value)).coerceAtLeast(0)
    fun fromOldPosition(position: Int): String = current(oldOrder.getOrNull(position))
}
