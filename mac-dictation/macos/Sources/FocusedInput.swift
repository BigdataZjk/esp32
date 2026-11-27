import AppKit
import ApplicationServices
import Carbon.HIToolbox

@MainActor
struct FocusedInput {
    enum Receipt {
        case confirmed
        case sent
    }

    private enum Target {
        case field(AXUIElement)
        case window(AXUIElement, activity: [UInt32])
    }

    private let target: Target
    private let pid: pid_t
    let application: String

    static func capture() throws -> FocusedInput {
        guard AXIsProcessTrusted() else { throw BridgeError.message("请在 Mac 授权辅助功能") }
        guard let app = NSWorkspace.shared.frontmostApplication else {
            throw BridgeError.message("请先点击输入框")
        }
        let pid = app.processIdentifier
        let name = app.bundleIdentifier ?? app.localizedName ?? "未知应用"
        let activity = inputActivity()
        let root = applicationElement(pid)
        if let focused = element(in: root, pid: pid) {
            guard isEditable(focused) else { throw BridgeError.message("请先点击可编辑的输入框") }
            return FocusedInput(target: .field(focused), pid: pid, application: name)
        }
        guard let window = elementAttribute(root, kAXFocusedWindowAttribute),
              !IsSecureEventInputEnabled(), CGPreflightPostEventAccess() else {
            throw BridgeError.message("请先点击输入框")
        }
        return FocusedInput(target: .window(window, activity: activity), pid: pid, application: name)
    }

    func insert(_ text: String) async throws -> Receipt {
        guard stillFocused else { throw BridgeError.message("焦点已切换，听写未插入") }
        let field: AXUIElement?
        if case .field(let element) = target {
            field = element
        } else {
            field = nil
        }
        let previousText = field.flatMap { Self.stringAttribute($0, kAXValueAttribute) }
        let previousSelection = field.flatMap(Self.selectedRange)
        if !CGPreflightPostEventAccess() {
            guard let field,
                  AXUIElementSetAttributeValue(field, kAXSelectedTextAttribute as CFString,
                                              text as CFString) == .success else {
                throw BridgeError.message("请在 Mac 重新授权辅助功能")
            }
            return try await confirmInsertion(text, in: field, previousText, previousSelection)
        }

        let source = CGEventSource(stateID: .combinedSessionState)
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_ANSI_V), keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_ANSI_V), keyDown: false)
        else { throw BridgeError.message("无法向输入框插入文本") }

        let pasteboard = NSPasteboard.general
        let previous = pasteboard.pasteboardItems?.compactMap { item -> NSPasteboardItem? in
            let snapshot = NSPasteboardItem()
            for type in item.types {
                guard let value = item.data(forType: type) else { continue }
                snapshot.setData(value, forType: type)
            }
            return snapshot.types.isEmpty ? nil : snapshot
        } ?? []
        guard stillFocused else { throw BridgeError.message("焦点已切换，听写未插入") }
        pasteboard.clearContents()
        var change = pasteboard.changeCount
        defer {
            if pasteboard.changeCount == change {
                pasteboard.clearContents()
                if !previous.isEmpty { pasteboard.writeObjects(previous) }
            }
        }
        guard pasteboard.setString(text, forType: .string) else {
            throw BridgeError.message("无法向输入框插入文本")
        }
        change = pasteboard.changeCount
        down.flags = .maskCommand
        up.flags = .maskCommand
        if let field {
            down.post(tap: .cghidEventTap)
            up.post(tap: .cghidEventTap)
            return try await confirmInsertion(text, in: field, previousText, previousSelection)
        }

        down.postToPid(pid)
        up.postToPid(pid)
        // Give the target time to read the pasteboard before restoring it.
        try await Task.sleep(for: .milliseconds(260))
        return .sent
    }

    private func confirmInsertion(_ text: String, in field: AXUIElement, _ previousText: String?,
                                  _ previousSelection: CFRange?) async throws -> Receipt {
        var currentText: String?
        for delay in [30, 50, 100, 180, 300] {
            try await Task.sleep(for: .milliseconds(delay))
            guard stillFocused else {
                throw BridgeError.message("输入框焦点已切换，无法确认听写结果")
            }
            currentText = Self.stringAttribute(field, kAXValueAttribute)
            if let currentText, currentText.contains(text), currentText != previousText {
                return .confirmed
            }
            if let currentText, let selection = previousSelection, selection.length > 0,
               let range = Range(NSRange(location: selection.location, length: selection.length), in: currentText),
               currentText[range] == text, let caret = Self.selectedRange(in: field),
               caret.location == selection.location + selection.length, caret.length == 0 {
                return .confirmed
            }
        }
        if currentText != nil {
            throw BridgeError.message("当前输入框未接收听写文字")
        }
        return .sent
    }

    private static func selectedRange(in field: AXUIElement) -> CFRange? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(field, kAXSelectedTextRangeAttribute as CFString, &value) == .success,
              let value, CFGetTypeID(value) == AXValueGetTypeID() else { return nil }
        var range = CFRange()
        guard AXValueGetValue(value as! AXValue, .cfRange, &range),
              range.location >= 0, range.length >= 0 else { return nil }
        return range
    }

    private var stillFocused: Bool {
        guard NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return false }
        let root = Self.applicationElement(pid)
        switch target {
        case .field(let field):
            guard let current = Self.element(in: root, pid: pid) else { return false }
            return CFEqual(field, current)
        case .window(let window, let activity):
            guard !IsSecureEventInputEnabled(),
                  let current = Self.elementAttribute(root, kAXFocusedWindowAttribute),
                  CFEqual(window, current) else { return false }
            if let field = Self.element(in: root, pid: pid), !Self.isEditable(field) { return false }
            return Self.inputActivity() == activity
        }
    }

    private static func inputActivity() -> [UInt32] {
        [CGEventType.keyDown, .leftMouseDown, .rightMouseDown, .otherMouseDown].map {
            CGEventSource.counterForEventType(.combinedSessionState, eventType: $0)
        }
    }

    private static func isEditable(_ field: AXUIElement) -> Bool {
        let role = stringAttribute(field, kAXRoleAttribute) ?? ""
        let subrole = stringAttribute(field, kAXSubroleAttribute)
        var writable: DarwinBoolean = false
        AXUIElementIsAttributeSettable(field, kAXSelectedTextAttribute as CFString, &writable)
        return subrole != kAXSecureTextFieldSubrole &&
            (writable.boolValue || [kAXTextFieldRole, kAXTextAreaRole, kAXComboBoxRole].contains(role))
    }

    private static func applicationElement(_ pid: pid_t) -> AXUIElement {
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.25)
        return app
    }

    private static func element(in app: AXUIElement, pid: pid_t) -> AXUIElement? {
        if let field = elementAttribute(app, kAXFocusedUIElementAttribute) { return field }
        if let window = elementAttribute(app, kAXFocusedWindowAttribute),
           let field = elementAttribute(window, kAXFocusedUIElementAttribute) {
            return field
        }

        let system = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(system, 0.25)
        guard let focused = elementAttribute(system, kAXFocusedUIElementAttribute) else { return nil }
        var focusedPID: pid_t = 0
        guard AXUIElementGetPid(focused, &focusedPID) == .success, focusedPID == pid else { return nil }
        return focused
    }

    private static func elementAttribute(_ element: AXUIElement, _ name: String) -> AXUIElement? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success,
              let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
        let result = value as! AXUIElement
        AXUIElementSetMessagingTimeout(result, 0.25)
        return result
    }

    private static func stringAttribute(_ element: AXUIElement, _ name: String) -> String? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success else {
            return nil
        }
        return value as? String
    }
}
