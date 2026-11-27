import Foundation
import WebKit

@MainActor
final class PhoneUsageConsole: NSObject, WKNavigationDelegate {
    let browser = WKWebView()
    var onChange: () -> Void = {}
    private var route: NSKeyValueObservation?
    private var pageOK = false

    override init() {
        super.init()
        browser.navigationDelegate = self
        let portal = DeepSeekUsagePage.portal
        route = browser.observe(\.url, options: [.new]) { [weak self] _, change in
            guard let url = change.newValue ?? nil, url.host == portal.host, url.path == portal.path else { return }
            Task { @MainActor [weak self] in self?.onChange() }
        }
    }

    func load() {
        guard !browser.isLoading else { return }
        browser.load(URLRequest(url: DeepSeekUsagePage.portal, timeoutInterval: 20))
    }

    func usage(at time: Date, key: String) async throws -> DeepSeekUsage {
        guard pageOK else { throw DeepSeekUsageError.unavailable }
        return try await DeepSeekUsagePage.usage(in: browser, at: time, key: key)
    }

    func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction,
                 decisionHandler: @escaping @MainActor (WKNavigationActionPolicy) -> Void) {
        if action.targetFrame?.isMainFrame == false {
            decisionHandler(.allow)
            return
        }
        guard let url = action.request.url, url.scheme == "https", url.host?.hasSuffix(".deepseek.com") == true else {
            decisionHandler(.cancel)
            return
        }
        if action.targetFrame == nil { webView.load(action.request) }
        decisionHandler(action.targetFrame == nil ? .cancel : .allow)
    }

    func webView(_ webView: WKWebView, decidePolicyFor response: WKNavigationResponse,
                 decisionHandler: @escaping @MainActor (WKNavigationResponsePolicy) -> Void) {
        if response.isForMainFrame {
            pageOK = response.response.url?.host == DeepSeekUsagePage.portal.host &&
                (response.response as? HTTPURLResponse)?.statusCode == 200
        }
        decisionHandler(.allow)
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) { onChange() }

    func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        pageOK = false
        onChange()
    }

    func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        pageOK = false
        onChange()
    }
}
