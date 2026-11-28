package dev.rdpplus.client

/** Windows primary/secondary/middle/X1/X2, driven exclusively by buttonState edges. */
object MouseButtons {
    data class Change(val index: Int, val down: Boolean)
    const val SIDE_MASK = 8 or 16
    private val masks = listOf(1, 2, 4, 8, 16)
    fun changes(previous: Int, current: Int): List<Change> = masks.mapIndexedNotNull { index, mask ->
        if ((previous and mask) == (current and mask)) null else Change(index, current and mask != 0)
    }
    fun sideChanges(previous: Int, current: Int) = changes(previous and SIDE_MASK, current and SIDE_MASK)
    fun withSideState(previous: Int, current: Int) = (previous and SIDE_MASK.inv()) or (current and SIDE_MASK)
}
