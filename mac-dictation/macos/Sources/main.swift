import AppKit

let app = NSApplication.shared
let bridge = Bridge()
app.setActivationPolicy(.accessory)
app.delegate = bridge
app.run()
