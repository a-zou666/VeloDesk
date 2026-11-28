package dev.rdpplus.audioout

import org.junit.Assert.*
import org.junit.Test

class PcmRingBufferTest {
    private fun pcm(first: Int, frames: Int)=ShortArray(frames*2){(first+it/2).toShort()}
    private fun ring()=PcmRingBuffer(8,4,2,2)

    @Test fun waitsUntilPrefilledAndReadsActualStereoFrames() {
        val ring=ring();val out=ShortArray(4)
        ring.offer(pcm(1,6));assertNull(ring.poll(out,2))
        ring.offer(pcm(7,2));assertEquals(2,ring.poll(out,2)!!.frames)
        assertArrayEquals(shortArrayOf(1,1,2,2),out)
    }
    @Test fun overflowDropsOldestBackToTargetAndMarksTheBoundary() {
        val ring=ring();val out=ShortArray(4)
        ring.offer(pcm(1,8));ring.poll(out,2)
        ring.offer(pcm(9,8))
        assertEquals(8,ring.snapshot().frames)
        assertEquals(1L,ring.snapshot().discards)
        assertEquals(6L,ring.snapshot().discardedFrames)
        assertTrue(ring.poll(out,2)!!.discontinuity)
        assertArrayEquals(shortArrayOf(9,9,10,10),out)
    }
    @Test fun lowWaterRequiresRefillingInsteadOfManufacturingSilence() {
        val ring=ring();val out=ShortArray(4)
        ring.offer(pcm(1,8));repeat(4){assertNotNull(ring.poll(out,2))}
        assertNull(ring.poll(out,2));assertTrue(ring.snapshot().refilling)
        ring.offer(pcm(9,6));assertNull(ring.poll(out,2))
        ring.offer(pcm(15,2));assertTrue(ring.poll(out,2)!!.discontinuity)
        assertArrayEquals(shortArrayOf(9,9,10,10),out)
    }
    @Test fun wraparoundPreservesOrder() {
        val ring=ring();val out=ShortArray(4)
        ring.offer(pcm(1,8));repeat(3){ring.poll(out,2)}
        ring.offer(pcm(9,8))
        for(expected in 7..15 step 2){ring.poll(out,2);assertEquals(expected.toShort(),out[0])}
    }
    @Test fun closeEndsBlockedReadAndRejectsMoreAudio() {
        val ring=ring();ring.close()
        assertNull(ring.readBlocking(ShortArray(4),2))
        assertFalse(ring.offer(pcm(1,2)))
    }
    @Test fun boundaryCrossfadeStartsNearTheOldSampleAndEndsAtTheNewAudio() {
        val fade=PcmBoundaryFade(1000)
        fade.apply(ShortArray(20){1000},10,false)
        val block=ShortArray(20){(-1000).toShort()}
        fade.apply(block,10,true)
        assertTrue(block[0]>-1000)
        assertEquals((-1000).toShort(),block[4])
        assertEquals((-1000).toShort(),block.last())
    }
}
