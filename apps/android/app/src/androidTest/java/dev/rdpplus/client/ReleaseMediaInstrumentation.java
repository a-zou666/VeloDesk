package dev.rdpplus.client;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.View;
import android.view.ViewGroup;
import android.view.KeyEvent;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.widget.TextView;
import org.webrtc.SurfaceViewRenderer;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicBoolean;

/** Uses only platform/JNI APIs; no dependency on app classes removed by R8. */
public class ReleaseMediaInstrumentation extends Instrumentation {
    private final AtomicInteger frames=new AtomicInteger();
    private final AtomicBoolean pending=new AtomicBoolean();
    private String metrics="";
    private SurfaceViewRenderer remoteSurface;
    private MotionEvent delta(float x,float y,float dx,float dy){
        long now=SystemClock.uptimeMillis();
        MotionEvent.PointerProperties props=new MotionEvent.PointerProperties();props.id=0;props.toolType=MotionEvent.TOOL_TYPE_MOUSE;
        MotionEvent.PointerCoords coords=new MotionEvent.PointerCoords();coords.x=x;coords.y=y;
        coords.setAxisValue(MotionEvent.AXIS_RELATIVE_X,dx);coords.setAxisValue(MotionEvent.AXIS_RELATIVE_Y,dy);
        return MotionEvent.obtain(now,now,MotionEvent.ACTION_MOVE,1,new MotionEvent.PointerProperties[]{props},new MotionEvent.PointerCoords[]{coords},0,0,1,1,55,0,InputDevice.SOURCE_MOUSE_RELATIVE,0);
    }
    private void keyboard(int action,int key,int meta){
        long now=SystemClock.uptimeMillis();
        sendKeySync(new KeyEvent(now,now,action,key,0,meta,-1,0,0,InputDevice.SOURCE_KEYBOARD));
    }
    private View named(View view,String text){
        if(view instanceof TextView && text.equals(((TextView)view).getText().toString()))return view;
        if(view instanceof ViewGroup)for(int i=0;i<((ViewGroup)view).getChildCount();i++){
            View found=named(((ViewGroup)view).getChildAt(i),text);if(found!=null)return found;
        }
        return null;
    }
    private void hover(View view,int action,float x,float y){
        MotionEvent.PointerProperties props=new MotionEvent.PointerProperties();props.id=0;props.toolType=MotionEvent.TOOL_TYPE_MOUSE;
        MotionEvent.PointerCoords coords=new MotionEvent.PointerCoords();coords.x=x;coords.y=y;
        MotionEvent event=MotionEvent.obtain(0,SystemClock.uptimeMillis(),action,1,new MotionEvent.PointerProperties[]{props},new MotionEvent.PointerCoords[]{coords},0,0,1,1,55,0,InputDevice.SOURCE_MOUSE,0);
        view.dispatchGenericMotionEvent(event);event.recycle();
    }
    @Override public void onCreate(Bundle args){super.onCreate(args);start();}
    private void inspect(View view){
        if(view instanceof SurfaceViewRenderer)remoteSurface=(SurfaceViewRenderer)view;
        if(view instanceof SurfaceViewRenderer && frames.get()<8 && pending.compareAndSet(false,true)){
            ((SurfaceViewRenderer)view).addFrameListener(bitmap->{if(bitmap!=null){frames.incrementAndGet();bitmap.recycle();}pending.set(false);},.1f);
        }
        if(view instanceof TextView && ((TextView)view).getText().toString().contains(" FPS"))metrics=((TextView)view).getText().toString();
        if(view instanceof ViewGroup)for(int i=0;i<((ViewGroup)view).getChildCount();i++)inspect(((ViewGroup)view).getChildAt(i));
    }
    @Override public void onStart(){
        Activity app=null;
        File file=new File(getTargetContext().getFilesDir(),"media-test-link.txt");
        try{
            if((getTargetContext().getApplicationInfo().flags&ApplicationInfo.FLAG_DEBUGGABLE)!=0)throw new Exception("Distribution is debuggable");
            String link=new String(Files.readAllBytes(file.toPath()),StandardCharsets.UTF_8).trim();
            app=startActivitySync(new Intent().setClassName(getTargetContext(),"dev.rdpplus.client.MainActivity").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).putExtra("pairing",link).putExtra("quality","fast"));
            Activity activity=app;
            long deadline=SystemClock.elapsedRealtime()+65000;
            while(SystemClock.elapsedRealtime()<deadline){runOnMainSync(()->inspect(activity.getWindow().getDecorView()));if(frames.get()>=8&&metrics.matches("(?s).*[0-9]+ FPS.*"))break;SystemClock.sleep(200);}
            if(frames.get()<8||!metrics.matches("(?s).*[0-9]+ FPS.*"))throw new Exception("No release video: "+metrics);
            for(int code:new int[]{KeyEvent.KEYCODE_A,KeyEvent.KEYCODE_B,KeyEvent.KEYCODE_C,KeyEvent.KEYCODE_1,KeyEvent.KEYCODE_2,KeyEvent.KEYCODE_3,KeyEvent.KEYCODE_SPACE,KeyEvent.KEYCODE_ENTER,KeyEvent.KEYCODE_DEL,KeyEvent.KEYCODE_ESCAPE})sendKeyDownUpSync(code);
            keyboard(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_CTRL_LEFT,KeyEvent.META_CTRL_ON);
            keyboard(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_C,KeyEvent.META_CTRL_ON);
            keyboard(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_C,KeyEvent.META_CTRL_ON);
            keyboard(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_CTRL_LEFT,0);
            final int[] center=new int[2];
            runOnMainSync(()->{View root=activity.getWindow().getDecorView();center[0]=root.getWidth()/2;center[1]=root.getHeight()/2;});
            long now=SystemClock.uptimeMillis();
            for(int action:new int[]{MotionEvent.ACTION_DOWN,MotionEvent.ACTION_UP}){
                MotionEvent.PointerProperties props=new MotionEvent.PointerProperties();props.id=0;props.toolType=MotionEvent.TOOL_TYPE_MOUSE;
                MotionEvent.PointerCoords coords=new MotionEvent.PointerCoords();coords.x=center[0];coords.y=center[1];coords.pressure=action==MotionEvent.ACTION_DOWN?1:0;
                MotionEvent mouse=MotionEvent.obtain(now,SystemClock.uptimeMillis(),action,1,new MotionEvent.PointerProperties[]{props},new MotionEvent.PointerCoords[]{coords},0,action==MotionEvent.ACTION_DOWN?MotionEvent.BUTTON_PRIMARY:0,1,1,0,0,InputDevice.SOURCE_MOUSE,0);
                if(!getUiAutomation().injectInputEvent(mouse,true))throw new Exception("Cannot inject fixture mouse event");mouse.recycle();SystemClock.sleep(100);
            }
            sendKeyDownUpSync(KeyEvent.KEYCODE_ESCAPE);SystemClock.sleep(600);
            if(activity.isFinishing())throw new Exception("Esc or left click closed the viewer");
            runOnMainSync(()->{remoteSurface.requestFocus();remoteSurface.requestPointerCapture();});
            AtomicBoolean captured=new AtomicBoolean();
            for(int i=0;i<30&&!captured.get();i++){runOnMainSync(()->captured.set(remoteSurface.hasPointerCapture()));SystemClock.sleep(100);}
            if(!captured.get())throw new Exception("Fixture pointer capture was not granted");
            runOnMainSync(()->{
                MotionEvent event=delta(900,500,4,-3);remoteSurface.dispatchCapturedPointerEvent(event);event.recycle();
                for(int i=0;i<50;i++){event=delta(400+i,800-i,0,0);remoteSurface.dispatchCapturedPointerEvent(event);event.recycle();}
                event=delta(700,500,-1,1);
                MotionEvent.PointerCoords coords=new MotionEvent.PointerCoords();coords.x=750;coords.y=560;coords.setAxisValue(MotionEvent.AXIS_RELATIVE_X,-3);coords.setAxisValue(MotionEvent.AXIS_RELATIVE_Y,2);
                event.addBatch(event.getEventTime()+1,new MotionEvent.PointerCoords[]{coords},0);remoteSurface.dispatchCapturedPointerEvent(event);event.recycle();
            });
            SystemClock.sleep(600);
            // Exercise actual capture-change callbacks and released hover routing
            // in the obfuscated distribution, with host logs verifying positions.
            java.util.regex.Matcher dimensions=java.util.regex.Pattern.compile("(\\d+)×(\\d+)").matcher(metrics);
            if(!dimensions.find())throw new Exception("Missing remote dimensions");
            int width=Integer.parseInt(dimensions.group(1)),height=Integer.parseInt(dimensions.group(2));
            StringBuilder targets=new StringBuilder();
            for(int round=0;round<3;round++){
                runOnMainSync(()->named(activity.getWindow().getDecorView(),"释放鼠标").performClick());
                for(int i=0;i<30;i++){
                    runOnMainSync(()->captured.set(remoteSurface.hasPointerCapture()));
                    if(!captured.get())break;SystemClock.sleep(50);
                }
                if(captured.get())throw new Exception("Release did not end capture");
                final int n=round;final int[] target=new int[2];
                runOnMainSync(()->{
                    View input=((ViewGroup)remoteSurface.getParent()).getChildAt(2);
                    float x=remoteSurface.getLeft()+(remoteSurface.getWidth()-1)*(0.25f+n*.1f);
                    float y=remoteSurface.getTop()+(remoteSurface.getHeight()-1)*.25f;
                    target[0]=(int)((x-remoteSurface.getLeft())*(width-1)/(remoteSurface.getWidth()-1));
                    target[1]=(int)((y-remoteSurface.getTop())*(height-1)/(remoteSurface.getHeight()-1));
                    hover(input,MotionEvent.ACTION_HOVER_MOVE,x,y);
                });
                SystemClock.sleep(350);
                runOnMainSync(()->{
                    View input=((ViewGroup)remoteSurface.getParent()).getChildAt(2);
                    // Exit callbacks may carry reset coordinates; they must not
                    // move the desktop cursor or synthesize a click/release.
                    for(int i=0;i<50;i++)hover(input,MotionEvent.ACTION_HOVER_EXIT,0,0);
                });
                targets.append(target[0]).append(',').append(target[1]).append(';');
                SystemClock.sleep(150);
                runOnMainSync(()->named(activity.getWindow().getDecorView(),"捕获鼠标").performClick());
                captured.set(false);
                for(int i=0;i<30&&!captured.get();i++){runOnMainSync(()->captured.set(remoteSurface.hasPointerCapture()));SystemClock.sleep(50);}
                if(!captured.get())throw new Exception("Recapture failed");
            }
            Bundle result=new Bundle();result.putString("stream","PASS: rendered="+frames.get()+", non-debug R8 APK: real video, Android-dispatched plain typing, Ctrl+C, Esc, left click, captured raw relative deltas, 50 idle samples, batched movement and 3 release/recapture cycles. releasedTargets="+targets+" "+metrics);finish(Activity.RESULT_OK,result);
        }catch(Throwable error){StringWriter trace=new StringWriter();error.printStackTrace(new PrintWriter(trace));Bundle result=new Bundle();result.putString("stream","FAIL: "+trace);finish(Activity.RESULT_CANCELED,result);}
        finally{file.delete();if(app!=null){Activity activity=app;runOnMainSync(activity::finish);}}
    }
}
