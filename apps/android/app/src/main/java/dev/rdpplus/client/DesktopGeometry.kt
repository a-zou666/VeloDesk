package dev.rdpplus.client

import kotlin.math.roundToInt

enum class DesktopDisplayMode(val label: String) { FIT("适应"), FILL("铺满") }

/** Local viewing state; remote input always uses the resulting DesktopGeometry. */
class DesktopTransform(var mode: DesktopDisplayMode = DesktopDisplayMode.FIT) {
    var zoom = 1f
        private set
    var panX = 0f
        private set
    var panY = 0f
        private set
    fun reset() { zoom = 1f; panX = 0f; panY = 0f }
    fun geometry(vw: Int, vh: Int, rw: Int, rh: Int) = DesktopGeometry.display(vw, vh, rw, rh, mode, zoom, panX, panY)
    fun pan(dx: Float, dy: Float, vw: Int, vh: Int, rw: Int, rh: Int) {
        val rect = geometry(vw, vh, rw, rh)
        panX = rect.left + dx - (vw - rect.width) / 2f
        panY = rect.top + dy - (vh - rect.height) / 2f
        constrain(vw, vh, rw, rh)
    }
    fun scale(factor: Float, focusX: Float, focusY: Float, vw: Int, vh: Int, rw: Int, rh: Int) {
        require(factor.isFinite() && factor > 0f)
        val before = geometry(vw, vh, rw, rh)
        zoom = (zoom * factor).coerceIn(.5f, 8f)
        val after = geometry(vw, vh, rw, rh)
        panX = focusX - (focusX - before.left) * after.width / before.width - (vw - after.width) / 2f
        panY = focusY - (focusY - before.top) * after.height / before.height - (vh - after.height) / 2f
        constrain(vw, vh, rw, rh)
    }
    private fun constrain(vw: Int, vh: Int, rw: Int, rh: Int) {
        val rect = geometry(vw, vh, rw, rh)
        panX = rect.left - (vw - rect.width) / 2f
        panY = rect.top - (vh - rect.height) / 2f
    }
}

/** One fitted rectangle for the video, cursor and absolute touch input. */
data class DesktopGeometry(val left: Int, val top: Int, val width: Int, val height: Int,
                           val remoteWidth: Int, val remoteHeight: Int) {
    fun remoteX(local: Float) = ((local - left) * (remoteWidth - 1) / (width - 1).coerceAtLeast(1)).coerceIn(0f, (remoteWidth - 1).toFloat())
    fun remoteY(local: Float) = ((local - top) * (remoteHeight - 1) / (height - 1).coerceAtLeast(1)).coerceIn(0f, (remoteHeight - 1).toFloat())
    fun localX(remote: Float) = left + remote * (width - 1) / (remoteWidth - 1).coerceAtLeast(1)
    fun localY(remote: Float) = top + remote * (height - 1) / (remoteHeight - 1).coerceAtLeast(1)
    fun contains(x: Float, y: Float) = x >= left && x < left + width && y >= top && y < top + height
    val sensitivity: Float get() = (remoteWidth-1).toFloat() / (width-1).coerceAtLeast(1)
    fun reveal(remoteY: Float, visibleHeight: Int): DesktopGeometry {
        val margin = minOf(96f, visibleHeight * .25f)
        val offset = (localY(remoteY) - visibleHeight * .45f).coerceIn(0f, (top + height - visibleHeight + margin).coerceAtLeast(0f))
        return copy(top = top - offset.roundToInt())
    }

    companion object {
        fun fit(viewWidth: Int, viewHeight: Int, remoteWidth: Int, remoteHeight: Int): DesktopGeometry {
            return display(viewWidth, viewHeight, remoteWidth, remoteHeight)
        }
        fun display(viewWidth: Int, viewHeight: Int, remoteWidth: Int, remoteHeight: Int,
                    mode: DesktopDisplayMode = DesktopDisplayMode.FIT, zoom: Float = 1f,
                    panX: Float = 0f, panY: Float = 0f): DesktopGeometry {
            val vw = viewWidth.coerceAtLeast(1); val vh = viewHeight.coerceAtLeast(1)
            val rw = remoteWidth.coerceAtLeast(1); val rh = remoteHeight.coerceAtLeast(1)
            require(zoom.isFinite() && zoom > 0f && panX.isFinite() && panY.isFinite())
            val scale = (if(mode == DesktopDisplayMode.FIT) minOf(vw.toFloat() / rw, vh.toFloat() / rh)
                         else maxOf(vw.toFloat() / rw, vh.toFloat() / rh)) * zoom
            val w = (rw * scale).roundToInt().coerceAtLeast(1)
            val h = (rh * scale).roundToInt().coerceAtLeast(1)
            fun origin(view: Int, image: Int, pan: Float) = if(image <= view) (view-image)/2
                else ((view-image)/2f+pan).roundToInt().coerceIn(view-image,0)
            return DesktopGeometry(origin(vw,w,panX),origin(vh,h,panY),w,h,rw,rh)
        }
    }
}
