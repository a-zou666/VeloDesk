package dev.rdpplus.client
import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.WifiInfo
import android.net.wifi.WifiManager
import android.os.Build
/** No SSID, BSSID, address or location permission request. */
object WifiSnapshot {
    fun read(context: Context): String {
        val cm=context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val caps=cm.getNetworkCapabilities(cm.activeNetwork)
        if(caps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) != true) return "WIFI connected=false"
        val info=if(Build.VERSION.SDK_INT >= 31) caps.transportInfo as? WifiInfo else {
            @Suppress("DEPRECATION")
            (context.getSystemService(Context.WIFI_SERVICE) as WifiManager).connectionInfo
        }
        if(info == null) return "WIFI connected=true sample=unavailable"
        val mhz=info.frequency
        val band=when(mhz){in 2400..2500->"2.4GHz";in 4900..5900->"5GHz";in 5925..7125->"6GHz";else->"unknown"}
        val channel=when(mhz){2484->14;in 2412..2472->(mhz-2407)/5;in 5000..5900->(mhz-5000)/5;in 5955..7115->(mhz-5950)/5;else->-1}
        return "WIFI connected=true rssi_dbm=${info.rssi} link_mbps=${info.linkSpeed} frequency_mhz=$mhz band=$band channel=$channel"
    }
}
