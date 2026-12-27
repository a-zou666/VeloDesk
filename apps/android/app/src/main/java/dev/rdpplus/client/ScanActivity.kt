package dev.rdpplus.client

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.camera2.*
import android.media.ImageReader
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.view.Surface
import android.view.TextureView
import android.widget.FrameLayout
import android.widget.TextView
import android.widget.Button
import android.widget.LinearLayout
import com.google.zxing.*
import com.google.zxing.common.HybridBinarizer

class ScanActivity:Activity(),TextureView.SurfaceTextureListener {
    private lateinit var preview:TextureView
    private lateinit var hint:TextView
    private val worker=HandlerThread("RDPPlus QR").apply{start()}
    private val handler=Handler(worker.looper)
    private var camera:CameraDevice?=null
    private var session:CameraCaptureSession?=null
    private var reader:ImageReader?=null
    private var display:Surface?=null
    @Volatile private var surfaceGeneration=0L
    @Volatile private var finished=false
    private var last=0L
    private lateinit var torch:Button
    private var torchOn=false
    private var previewRequest:CaptureRequest.Builder?=null
    private var hasFlash=false
    private fun dp(v:Int)=UiTheme.dp(this,v)
    private fun cameraFailed(message:String) { runOnUiThread { hint.text=message;torch.isEnabled=false;torch.tooltipText=message } }
    private fun clearCameraResources(generation:Long, expectedCamera:CameraDevice?=null) {
        if (generation != surfaceGeneration) return
        if (expectedCamera != null && camera != null && camera !== expectedCamera) return
        session?.close()
        session=null
        camera?.close()
        camera=null
        reader?.close()
        reader=null
        display?.release()
        display=null
        previewRequest=null
        hasFlash=false
        torchOn=false
    }
    override fun onCreate(savedInstanceState:Bundle?){super.onCreate(savedInstanceState)
        val frame=FrameLayout(this);preview=TextureView(this).apply{surfaceTextureListener=this@ScanActivity};frame.addView(preview,FrameLayout.LayoutParams(-1,-1))
        hint=TextView(this).apply{text="正在打开相机…";textSize=17f;setTextColor(UiTheme.ink);setBackgroundColor(0xE6FFFFFF.toInt());setPadding(dp(12),dp(16),dp(12),dp(16));gravity=android.view.Gravity.CENTER}
        val panel=LinearLayout(this).apply { orientation=LinearLayout.VERTICAL;setBackgroundColor(UiTheme.surface);addView(hint) }
        val row=LinearLayout(this)
        fun action(label:String,run:()->Unit)=Button(this).apply { text=label;isAllCaps=false;background=UiTheme.buttonBackground(this@ScanActivity,false);setTextColor(UiTheme.buttonText(false));setOnClickListener { run() };row.addView(this,LinearLayout.LayoutParams(0,dp(48),1f)) }
        action("关闭") { finished=true;finish() }
        torch=action("手电筒") {
            val request=previewRequest
            if(request!=null)try {
                torchOn=!torchOn;request.set(CaptureRequest.FLASH_MODE,if(torchOn)CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
                session?.setRepeatingRequest(request.build(),null,handler);torch.text=if(torchOn)"关闭手电筒" else "手电筒"
            } catch(e:CameraAccessException) { hint.text="手电筒暂不可用，请增加环境光线" }
        }.apply { isEnabled=false;tooltipText="相机尚未就绪" }
        action("改用设备码") { finished=true;setResult(RESULT_FIRST_USER,Intent().putExtra("manual",true));finish() }
        panel.addView(row);frame.addView(panel,FrameLayout.LayoutParams(-1,-2,android.view.Gravity.BOTTOM));setContentView(frame)
        if(checkSelfPermission(Manifest.permission.CAMERA)!=PackageManager.PERMISSION_GRANTED)requestPermissions(arrayOf(Manifest.permission.CAMERA),9)
    }
    override fun onRequestPermissionsResult(requestCode:Int,permissions:Array<out String>,grantResults:IntArray){super.onRequestPermissionsResult(requestCode,permissions,grantResults);if(requestCode==9){if(grantResults.firstOrNull()==PackageManager.PERMISSION_GRANTED){if(preview.isAvailable)openCamera()}else{hint.text="未开启相机权限，可返回使用设备码连接"}}}
    private fun openCamera(){if(finished||camera!=null||checkSelfPermission(Manifest.permission.CAMERA)!=PackageManager.PERMISSION_GRANTED)return
        val generation=++surfaceGeneration
        try{val manager=getSystemService(CAMERA_SERVICE) as CameraManager
            val id=manager.cameraIdList.firstOrNull{manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING)==CameraCharacteristics.LENS_FACING_BACK}?:manager.cameraIdList.first()
            hasFlash=manager.getCameraCharacteristics(id).get(CameraCharacteristics.FLASH_INFO_AVAILABLE)==true
            runOnUiThread { torch.tooltipText=if(hasFlash)"相机尚未就绪" else "此设备没有闪光灯" }
            val map=manager.getCameraCharacteristics(id).get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)!!
            val size=map.getOutputSizes(ImageFormat.YUV_420_888).filter{it.width<=1280&&it.height<=1280}.maxByOrNull{it.width*it.height}?:map.getOutputSizes(ImageFormat.YUV_420_888).minBy{it.width*it.height}
            preview.surfaceTexture!!.setDefaultBufferSize(size.width,size.height);display=Surface(preview.surfaceTexture)
            reader=ImageReader.newInstance(size.width,size.height,ImageFormat.YUV_420_888,2).also { it.setOnImageAvailableListener({source->
                if(finished||generation!=surfaceGeneration)return@setOnImageAvailableListener
                val image=source.acquireLatestImage()?:return@setOnImageAvailableListener
                try{val now=android.os.SystemClock.elapsedRealtime();if(finished||generation!=surfaceGeneration||now-last<400)return@setOnImageAvailableListener;last=now
                    val plane=image.planes[0];val buffer=plane.buffer;val width=image.width;val height=image.height;val bytes=ByteArray(width*height)
                    for(y in 0 until height)for(x in 0 until width)bytes[y*width+x]=buffer.get(y*plane.rowStride+x*plane.pixelStride)
                    val bitmap=BinaryBitmap(HybridBinarizer(PlanarYUVLuminanceSource(bytes,width,height,0,0,width,height,false)))
                    val result=MultiFormatReader().decode(bitmap,mapOf(DecodeHintType.POSSIBLE_FORMATS to listOf(BarcodeFormat.QR_CODE),DecodeHintType.TRY_HARDER to true))
                    if(result.text.startsWith("rdpplus://")){finished=true;runOnUiThread{setResult(RESULT_OK,Intent().putExtra("link",result.text));finish()}}
                }catch(_:ReaderException){ /* No complete QR code in this frame. */ }
                catch(e:Exception){android.util.Log.e("RDPPlusScan","QR decoding failed",e);cameraFailed("二维码识别失败，可改用设备码连接")}
                finally{image.close()}
            },handler) }
            manager.openCamera(id,object:CameraDevice.StateCallback(){
                override fun onOpened(device:CameraDevice){
                    if(finished||generation!=surfaceGeneration){device.close();return}
                    val outputDisplay=display
                    val outputReader=reader
                    if(outputDisplay==null||outputReader==null){device.close();clearCameraResources(generation);return}
                    camera=device
                    if(finished||generation!=surfaceGeneration){camera=null;device.close();return}
                    val outputs=listOf(outputDisplay,outputReader.surface)
                    try {
                        device.createCaptureSession(outputs,object:CameraCaptureSession.StateCallback(){
                            override fun onConfigured(s:CameraCaptureSession){
                                if(finished||generation!=surfaceGeneration||camera!==device){s.close();return}
                                try {
                                    session=s
                                    val request=device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply{outputs.forEach{addTarget(it)};set(CaptureRequest.CONTROL_AF_MODE,CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE)}
                                    previewRequest=request
                                    s.setRepeatingRequest(request.build(),null,handler)
                                    runOnUiThread {hint.text="将电脑上的二维码放入画面";torch.isEnabled=hasFlash;torch.tooltipText=if(hasFlash)"" else "此设备没有闪光灯"}
                                } catch(e:Exception) {
                                    s.close()
                                    if(generation==surfaceGeneration&&camera===device){clearCameraResources(generation,device);cameraFailed("相机无法打开，可使用设备码连接")}
                                }
                            }
                            override fun onConfigureFailed(s:CameraCaptureSession){
                                s.close()
                                if(generation==surfaceGeneration&&camera===device){clearCameraResources(generation,device);cameraFailed("相机无法打开，可使用设备码连接")}
                            }
                        },handler)
                    } catch(e:Exception) {
                        device.close()
                        if(generation==surfaceGeneration&&camera===device){clearCameraResources(generation,device);cameraFailed("相机无法打开，可使用设备码连接")}
                    }
                }
                override fun onDisconnected(device:CameraDevice){
                    device.close()
                    if(generation==surfaceGeneration){clearCameraResources(generation,device);cameraFailed("相机连接已中断，可使用设备码连接")}
                }
                override fun onError(device:CameraDevice,error:Int){
                    device.close()
                    if(generation==surfaceGeneration){clearCameraResources(generation,device);cameraFailed("相机不可用，可使用设备码连接")}
                }
            },handler)
        }catch(e:Exception){android.util.Log.e("RDPPlusScan","Camera open failed",e);if(generation==surfaceGeneration){clearCameraResources(generation);cameraFailed("相机不可用，可使用设备码连接")}}
    }
    override fun onSurfaceTextureAvailable(surface:SurfaceTexture,width:Int,height:Int){openCamera()}
    override fun onSurfaceTextureSizeChanged(surface:SurfaceTexture,width:Int,height:Int){}
    override fun onSurfaceTextureUpdated(surface:SurfaceTexture){}
    override fun onSurfaceTextureDestroyed(surface:SurfaceTexture):Boolean {val generation=++surfaceGeneration;clearCameraResources(generation);return true}
    override fun onDestroy(){finished=true;val generation=++surfaceGeneration;clearCameraResources(generation);worker.quitSafely();super.onDestroy()}
}
