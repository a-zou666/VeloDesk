package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class DesktopGeometryTest {
    @Test fun matchingAspectFillsTheWholeScreenWithoutLetterbox() {
        // Tablet 16:10 and phone screens whose ratio matches the remote desktop.
        for((vw,vh,rw,rh) in listOf(
            listOf(2560,1600,1728,1080),listOf(1728,1080,1728,1080),
            listOf(1920,1200,1920,1200),listOf(1200,1920,1200,1920))) {
            val fit=DesktopGeometry.display(vw,vh,rw,rh,DesktopDisplayMode.FIT)
            assertTrue("width $vw x $vh", kotlin.math.abs(fit.width-vw)<=2)
            assertTrue("height $vw x $vh", kotlin.math.abs(fit.height-vh)<=2)
            assertEquals(0,fit.left);assertEquals(0,fit.top)
        }
    }
    @Test fun fillAndZoomPanRoundTripAndStayWithinImage() {
        for((vw,vh) in listOf(2670 to 1200,1200 to 2670,2560 to 1600,1600 to 2560)) {
            val fill=DesktopGeometry.display(vw,vh,1920,1200,DesktopDisplayMode.FILL)
            assertTrue(fill.width>=vw && fill.height>=vh)
            val transform=DesktopTransform(DesktopDisplayMode.FILL)
            transform.scale(2f,vw*.5f,vh*.5f,vw,vh,1920,1200)
            transform.pan(-330f,180f,vw,vh,1920,1200)
            val zoom=transform.geometry(vw,vh,1920,1200)
            for((px,py) in listOf(0f to 0f,vw*.5f to vh*.5f,(vw-1f) to (vh-1f))) {
                assertEquals(px,zoom.localX(zoom.remoteX(px)),.02f)
                assertEquals(py,zoom.localY(zoom.remoteY(py)),.02f)
            }
            transform.pan(100000f,-100000f,vw,vh,1920,1200)
            val edge=transform.geometry(vw,vh,1920,1200)
            assertEquals(0,edge.left);assertEquals(vh-edge.height,edge.top)
            transform.reset();assertEquals(fill,transform.geometry(vw,vh,1920,1200))
        }
    }
    @Test fun pinchAnchorAndShrinkInFitMode() {
        val t=DesktopTransform();t.scale(2f,600f,400f,1200,800,1920,1200)
        val g=t.geometry(1200,800,1920,1200)
        assertEquals(959.5f,g.remoteX(600f),2f);assertEquals(599.5f,g.remoteY(400f),2f)
        t.scale(.25f,600f,400f,1200,800,1920,1200)
        assertEquals(.5f,t.zoom,0f);assertEquals(600,t.geometry(1200,800,1920,1200).width)
    }
    @Test fun relativeMouseUsesExactScaleWhenHighlyZoomed() {
        val g=DesktopGeometry.display(2670,1200,1920,1200,DesktopDisplayMode.FILL,8f)
        val x=700f
        assertEquals(g.remoteX(x+10)-g.remoteX(x),10*g.sensitivity,.001f)
        assertTrue(g.sensitivity<.5f)
    }
    @Test fun cutoutOffsetAndRotationMapVisiblePixelsToRemote() {
        for((vw,vh,left,top) in listOf(listOf(2670,1200,84,0),listOf(1200,2670,0,84))) {
            for(mode in DesktopDisplayMode.values()) {
                val g=DesktopGeometry.display(vw-left,vh-top,1920,1200,mode,2f,-130f,75f)
                val screenX=left+(vw-left)*.4f;val screenY=top+(vh-top)*.6f
                assertEquals(screenX,left+g.localX(g.remoteX(screenX-left)),.02f)
                assertEquals(screenY,top+g.localY(g.remoteY(screenY-top)),.02f)
            }
        }
    }
    @Test fun keyboardRevealsBottomInputWithoutChangingScaleAndClosingRestoresFit() {
        val original = DesktopGeometry.fit(2400,1080,1728,1080)
        val panned = original.reveal(1079f,432)
        assertEquals(original.width,panned.width); assertEquals(original.height,panned.height)
        assertTrue(panned.top < original.top)
        assertTrue(panned.localY(1079f) in 0f..(432f - 40f))
        assertEquals(1079f,panned.remoteY(panned.localY(1079f)),.01f)
        assertEquals(original,DesktopGeometry.fit(2400,1080,1728,1080))
    }
    @Test fun videoAndInputShareAllFourEdgesAcrossRotationsAndKeyboardSizes() {
        for ((vw, vh) in listOf(720 to 1280, 1280 to 720, 2400 to 1080, 1280 to 250, 1600 to 2560)) {
            for ((rw, rh) in listOf(1728 to 1080, 1920 to 1080, 640 to 360, 1080 to 1920)) {
                val fit = DesktopGeometry.fit(vw, vh, rw, rh)
                assertTrue(fit.left >= 0 && fit.top >= 0 && fit.left + fit.width <= vw && fit.top + fit.height <= vh)
                assertEquals(rw.toFloat() / rh, fit.width.toFloat() / fit.height, .015f)
                for ((x, y) in listOf(0f to 0f, (rw - 1f) to 0f, 0f to (rh - 1f), (rw - 1f) to (rh - 1f))) {
                    assertEquals(x, fit.remoteX(fit.localX(x)), .01f)
                    assertEquals(y, fit.remoteY(fit.localY(y)), .01f)
                }
                assertEquals(0f, fit.remoteX(-1000f), 0f)
                assertEquals(rw - 1f, fit.remoteX(vw + 1000f), 0f)
            }
        }
    }
    @Test fun portraitDoesNotCropLandscapeDesktop() {
        val fit = DesktopGeometry.fit(720, 1280, 1728, 1080)
        assertEquals(720, fit.width); assertEquals(450, fit.height)
        assertEquals(415, fit.top)
        assertFalse(fit.contains(360f, 50f))
        assertTrue(fit.contains(360f, 500f))
    }
}
