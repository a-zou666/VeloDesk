package dev.rdpplus.client
import android.content.Context
import android.view.ViewGroup

/** Wraps whole 48 dp targets onto new lines rather than shrinking them; `gap` spaces them. */
class ToolbarFlow(context: Context): ViewGroup(context) {
    var gap = 0
    override fun onMeasure(widthMeasureSpec:Int,heightMeasureSpec:Int) {
        val width=MeasureSpec.getSize(widthMeasureSpec);var x=0;var y=0;var line=0
        for(i in 0 until childCount) {
            val child=getChildAt(i)
            if(child.visibility==GONE)continue
            measureChild(child,widthMeasureSpec,MeasureSpec.makeMeasureSpec(0,MeasureSpec.UNSPECIFIED))
            if(x>0 && x+child.measuredWidth>width) { x=0;y+=line+gap;line=0 }
            x+=child.measuredWidth+gap;line=maxOf(line,child.measuredHeight)
        }
        setMeasuredDimension(width,resolveSize(y+line,heightMeasureSpec))
    }
    override fun onLayout(changed:Boolean,l:Int,t:Int,r:Int,b:Int) {
        var x=0;var y=0;var line=0
        for(i in 0 until childCount) {
            val child=getChildAt(i)
            if(child.visibility==GONE)continue
            if(x>0 && x+child.measuredWidth>width) { x=0;y+=line+gap;line=0 }
            child.layout(x,y,x+child.measuredWidth,y+child.measuredHeight)
            x+=child.measuredWidth+gap;line=maxOf(line,child.measuredHeight)
        }
    }
    override fun generateDefaultLayoutParams()=LayoutParams(LayoutParams.WRAP_CONTENT,LayoutParams.WRAP_CONTENT)
}
