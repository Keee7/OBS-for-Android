public class ScrollCacheTestRunner {
    private static native int nativeRun();
    public static void main(String[] args) {
        String libDir = args[0];
        String testSo = args[1];
        System.load(libDir + "/libc++_shared.so");
        System.load(libDir + "/libQt6Core_arm64-v8a.so");
        System.load(libDir + "/libQt6Gui_arm64-v8a.so");
        System.load(libDir + "/libQt6Widgets_arm64-v8a.so");
        System.load(testSo);
        int rc = nativeRun();
        System.exit(rc);
    }
}
