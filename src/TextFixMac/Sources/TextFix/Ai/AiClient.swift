// SPDX-License-Identifier: GPL-3.0-only
import Foundation

struct AiRequest {
    let apiKey: String
    let model: String
    let systemPrompt: String
    let provider: AiProvider
    let useZeroDataRetention: Bool
    let disableReasoning: Bool
    let totalBudgetMs: Int
}

struct AiResult {
    let text: String
    let fellBackFromZdr: Bool
}

/// One chat completion, with the policy that took a while to get right: three attempts with
/// backoff and an honoured Retry-After, zero-data-retention-first routing with a single downgrade,
/// reasoning suppression with a per-model fallback for routes that refuse it, and a prompt-cache
/// breakpoint on the system message. Nothing about the user is sent beyond the text they asked to
/// have fixed.
///
/// A port of the Windows agent's AiClient, which is itself a port of the OpenRouterClient in the
/// WisprBoard Android keyboard (GPL-3.0-only), which is where this project's licence comes from.
enum AiClient {
    private static let maxAttempts = 3
    private static let readTimeout: TimeInterval = 90
    private static let minBudgetedReadTimeout: TimeInterval = 1
    private static let maxRetryAfterMs = 30_000
    private static let maxResponseBytes = 1_000_000
    private static let maxErrorBytes = 64 * 1024

    private static let appReferer = "https://github.com/Turtlecute33/TextFix"
    private static let appTitle = "TextFix"
    private static let appCategories = "writing-assistant"

    private static let prewarmTimeout: TimeInterval = 5

    /// How long after the last contact a pooled connection is taken to be open. OpenRouter keeps
    /// an idle connection for minutes. PayPerQ closes it after 5 seconds (`Keep-Alive: timeout=5`),
    /// so a longer gap there skips the pre-warm exactly when the connection is gone.
    private static func prewarmMinGapMs(_ provider: AiProvider) -> Int {
        provider == .payPerQ ? 4_000 : 90_000
    }

    private static let session: URLSession = {
        let configuration = URLSessionConfiguration.ephemeral
        // Per-attempt deadlines are set on each request instead, so a retry budget can shorten
        // later attempts without shortening the first one.
        configuration.timeoutIntervalForRequest = readTimeout
        configuration.timeoutIntervalForResource = 300
        configuration.httpMaximumConnectionsPerHost = 4
        configuration.httpShouldUsePipelining = false
        // A captive portal or a dead network must fail fast and say so, not park the user's fix in
        // a queue until the Wi-Fi comes back.
        configuration.waitsForConnectivity = false
        configuration.requestCachePolicy = .reloadIgnoringLocalCacheData
        configuration.urlCache = nil
        configuration.httpCookieStorage = nil
        configuration.httpShouldSetCookies = false
        return URLSession(configuration: configuration, delegate: RedirectRefuser(), delegateQueue: nil)
    }()

    /// URLSession follows redirects on its own, and a followed 307 or 308 sends the POST body -
    /// the user's text - to whatever host the response names. Both providers answer at the URL
    /// they document, so a redirect is refused and reported as the error it is, the same as the
    /// Windows agent's AllowAutoRedirect = false.
    private final class RedirectRefuser: NSObject, URLSessionTaskDelegate {
        func urlSession(
            _ session: URLSession, task: URLSessionTask,
            willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
            completionHandler: @escaping (URLRequest?) -> Void
        ) {
            completionHandler(nil)
        }
    }

    /// Small shared state: the last time we touched the provider (so a pre-warm does not fire on
    /// every hotkey press) and the set of models we have already warned about a ZDR downgrade for.
    private final class State {
        private let lock = NSLock()
        private var lastContact = Date.distantPast
        private var prewarmInFlight = false
        private var zdrWarned: Set<String> = []

        func beginPrewarmIfDue(gapMs: Int) -> Bool {
            lock.locked {
                if prewarmInFlight { return false }
                if Date().timeIntervalSince(lastContact) * 1000 < Double(gapMs) { return false }
                prewarmInFlight = true
                return true
            }
        }

        func endPrewarm() { lock.locked { prewarmInFlight = false } }

        func touch() { lock.locked { lastContact = Date() } }

        func shouldWarnAboutZdr(_ model: String) -> Bool {
            lock.locked { zdrWarned.insert(model).inserted }
        }
    }

    private static let state = State()

    static func shouldWarnAboutZdrFallback(_ model: String) -> Bool { state.shouldWarnAboutZdr(model) }

    /// Opens a pooled TCP+TLS connection to the provider ahead of the real request, so the
    /// handshake overlaps with the user's own think time instead of being charged to the wait.
    /// Worth 30-200 ms on OpenRouter and 300-600 ms on PayPerQ. Sends no Authorization header and
    /// no payload: nothing that identifies the user leaves the machine, only a handshake to a host
    /// they have already chosen to use.
    static func prewarm(_ provider: AiProvider) {
        guard state.beginPrewarmIfDue(gapMs: prewarmMinGapMs(provider)) else { return }
        Task.detached(priority: .utility) {
            defer { state.endPrewarm() }
            var request = URLRequest(url: provider.prewarmEndpoint)
            request.httpMethod = "GET"
            request.timeoutInterval = prewarmTimeout
            // Reading the body is what returns the socket to the pool; without it the whole
            // exercise is a no-op. Unauthenticated, and each endpoint answers with a few bytes.
            if (try? await session.data(for: request)) != nil {
                state.touch()
            }
            // Speculative by definition. Never surfaced, and never logged with the URL.
        }
    }

    static func fixText(_ userText: String, _ req: AiRequest) async throws -> AiResult {
        // Stamped once, not per attempt: the ZDR downgrade below enters the retry loop a second
        // time and must not be handed a fresh full budget. A monotonic clock, as TickCount64 on
        // Windows: a change of the system clock must not make the budget longer or shorter.
        let deadline = ContinuousClock.now + .milliseconds(req.totalBudgetMs)

        // The two providers share model slugs, and a fact learned on one says nothing about the
        // other, so the provider is part of the key.
        let routeKey = "\(req.provider.pref)|\(req.model)"
        var suppressReasoning = req.disableReasoning
            && RouteFacts.shared.isReasoningControlKnownRejected(routeKey)
        let zdrWanted = req.provider == .openRouter && req.useZeroDataRetention
        // A model whose ZDR route we already found missing would otherwise pay for a doomed
        // attempt on every single fix just to rediscover it.
        let zdrSuppressed = zdrWanted && RouteFacts.shared.isZdrKnownUnavailable(routeKey)
        // Reported even when it comes from the cache rather than a live refusal, so the caller
        // knows about every affected request and not only the first one in 30 minutes.
        var fellBack = zdrSuppressed
        let requestZdr = zdrWanted && !zdrSuppressed

        func chatTuningApplies() -> Bool {
            req.disableReasoning && !suppressReasoning
        }

        func withRetries(zdr: Bool) async throws -> String {
            var lastError: AiError?
            var delayOverrideMs = -1
            var skipBackoff = false

            for attempt in 0..<maxAttempts {
                try Task.checkCancellation()
                // A fallback can come after an error at the end of the budget. Do not send the
                // text again when too little time is left: that attempt can only time out.
                if seconds(ContinuousClock.now.duration(to: deadline)) < minBudgetedReadTimeout {
                    throw lastError ?? AiError(message: "Request timed out")
                }
                let started = Date()
                func elapsedMs() -> Int { Int(Date().timeIntervalSince(started) * 1000) }
                do {
                    let answer = try await perform(
                        userText: userText, req: req, enforceZdr: zdr,
                        disableReasoning: chatTuningApplies(), deadline: deadline)
                    // Read now: the log builds its message later, on its own queue.
                    let ms = elapsedMs()
                    Log.debug("Attempt \(attempt + 1) answered in \(ms) ms")
                    return answer
                } catch let error as AiError {
                    let ms = elapsedMs()
                    Log.debug("Attempt \(attempt + 1) failed (status \(error.statusCode)) after \(ms) ms")
                    if zdr, req.provider == .openRouter,
                       RouteFacts.isZdrRouteUnavailable(error.statusCode, error.errorBody) {
                        throw AiError(
                            message: "No zero data retention route is available for this model",
                            statusCode: error.statusCode,
                            retryAfterMs: error.retryAfterMs,
                            errorBody: error.errorBody)
                    }
                    if !zdr, deniesDataCollection(req),
                       RouteFacts.isZdrRouteUnavailable(error.statusCode, error.errorBody) {
                        // Deliberately no status code: the 404 behind this would otherwise be
                        // reported as "model not found", which sends the user looking in the wrong
                        // place.
                        throw AiError(
                            message: "No provider of this model meets your privacy setting. Pick another "
                                + "model, or turn off zero data retention in settings.")
                    }
                    if !AiStatus.isRetryable(error.statusCode) || attempt == maxAttempts - 1 { throw error }
                    lastError = error
                    delayOverrideMs = (error.statusCode == 429 || error.statusCode == 503) && error.retryAfterMs > 0
                        ? error.retryAfterMs : -1
                    // A 200 with an unusable body is an upstream hiccup, not congestion. Backing
                    // off before repeating it is dead time the user spends watching a spinner.
                    skipBackoff = error.statusCode == AiStatus.unusableResponse
                } catch let error as URLError {
                    if error.code == .cancelled { throw CancellationError() }
                    // Connect phase: the route is black-holed or behind a captive portal. Two more
                    // handshakes will not find a path, they just make the user wait for the same
                    // error.
                    if isUnreachable(error) {
                        throw AiError(message: AiErrors.userFacing(error, fallback: "Could not reach the provider"))
                    }
                    // Never propagate the underlying error text: on some stacks it carries the
                    // full request URL and headers, Authorization included.
                    let wrapped = AiError(message: AiErrors.userFacing(error, fallback: "Network error"))
                    if attempt == maxAttempts - 1 { throw wrapped }
                    lastError = wrapped
                    delayOverrideMs = -1
                }

                var delayMs = skipBackoff ? 0
                    : delayOverrideMs > 0 ? delayOverrideMs
                    : min(500 << attempt, 4_000)
                skipBackoff = false
                // Sleeping past the budget would burn the remaining wait doing nothing, and a
                // Retry-After longer than the budget can never be honoured anyway.
                if ContinuousClock.now + .milliseconds(delayMs) >= deadline {
                    throw lastError ?? AiError(message: "Request timed out")
                }
                if delayMs > 0 {
                    if delayMs > maxRetryAfterMs { delayMs = maxRetryAfterMs }
                    try await Task.sleep(nanoseconds: UInt64(delayMs) * 1_000_000)
                }
            }
            throw lastError ?? AiError(message: "Request failed")
        }

        // A handful of routes reject reasoning:{enabled:false} outright rather than ignoring it.
        // That answer is a non-retryable 400, so this costs at most one attempt, and the verdict
        // is remembered per model so the next request does not relearn it.
        func attemptWithReasoningFallback(zdr: Bool) async throws -> String {
            do {
                return try await withRetries(zdr: zdr)
            } catch let error as AiError
                where chatTuningApplies() && RouteFacts.isReasoningControlRejected(error.statusCode, error.errorBody) {
                suppressReasoning = true
                RouteFacts.shared.markReasoningControlRejected(routeKey)
                return try await withRetries(zdr: zdr)
            }
        }

        let text: String
        do {
            text = try await attemptWithReasoningFallback(zdr: requestZdr)
        } catch let error as AiError
            where requestZdr && RouteFacts.isZdrRouteUnavailable(error.statusCode, error.errorBody) {
            // No zero-retention route. Retry once, but never down to "anything goes": the retry
            // still refuses every provider that keeps the text to train on (see
            // deniesDataCollection), and fails rather than go further.
            if RouteFacts.isZdrVerdictCacheable(error.statusCode, error.errorBody) {
                RouteFacts.shared.markZdrUnavailable(routeKey)
            }
            Log.info("No zero-data-retention route; retrying with data collection denied")
            fellBack = true
            text = try await attemptWithReasoningFallback(zdr: false)
        }
        return AiResult(text: text, fellBackFromZdr: fellBack)
    }

    // ---- one attempt ----

    private static func perform(
        userText: String, req: AiRequest, enforceZdr: Bool, disableReasoning: Bool,
        deadline: ContinuousClock.Instant
    ) async throws -> String {
        var request = URLRequest(url: req.provider.chatEndpoint)
        request.httpMethod = "POST"
        request.timeoutInterval = effectiveReadTimeout(deadline)
        request.setValue("Bearer \(req.apiKey)", forHTTPHeaderField: "Authorization")
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        if req.provider == .openRouter {
            request.setValue(appReferer, forHTTPHeaderField: "HTTP-Referer")
            request.setValue(appTitle, forHTTPHeaderField: "X-OpenRouter-Title")
            request.setValue(appCategories, forHTTPHeaderField: "X-OpenRouter-Categories")
        }
        request.httpBody = buildRequestBody(
            userText: userText, req: req, enforceZdr: enforceZdr, disableReasoning: disableReasoning)

        defer { state.touch() }

        let (data, response) = try await data(for: request, deadline: deadline)
        guard let http = response as? HTTPURLResponse else {
            throw AiError(message: "Malformed API response", statusCode: AiStatus.unusableResponse)
        }

        if !(200...299).contains(http.statusCode) {
            let body = String(decoding: data.prefix(maxErrorBytes), as: UTF8.self)
            throw AiError(
                message: "API error: \(http.statusCode)",
                statusCode: http.statusCode,
                retryAfterMs: parseRetryAfterMs(http),
                errorBody: body)
        }
        guard data.count <= maxResponseBytes else {
            // Refused, not cut: a cut body does not parse, and three more requests would end the
            // same way.
            throw AiError(message: "The answer of the provider was too large.")
        }
        return try parseContent(String(decoding: data, as: UTF8.self))
    }

    /// One request that ends at the deadline at the latest.
    ///
    /// The timeout of URLSession is an idle timeout: it starts again each time bytes arrive. A
    /// provider that sends keep-alive bytes before its answer could hold one attempt for minutes,
    /// while `requestBudgetMs` promises a wall clock for the full fix. The second task is that
    /// clock.
    private static func data(
        for request: URLRequest, deadline: ContinuousClock.Instant
    ) async throws -> (Data, URLResponse) {
        try await withThrowingTaskGroup(of: (Data, URLResponse)?.self) { group in
            defer { group.cancelAll() }
            group.addTask { try await session.data(for: request) }
            group.addTask {
                try await Task.sleep(until: deadline, clock: .continuous)
                return nil
            }
            guard let first = try await group.next(), let answer = first else {
                throw AiError(message: "Request timed out")
            }
            return answer
        }
    }

    /// Remaining read budget, or the configured timeout when the budget is not binding.
    private static func effectiveReadTimeout(_ deadline: ContinuousClock.Instant) -> TimeInterval {
        let remaining = seconds(ContinuousClock.now.duration(to: deadline))
        if remaining >= readTimeout { return readTimeout }
        return max(remaining, minBudgetedReadTimeout)
    }

    private static func seconds(_ duration: Duration) -> TimeInterval {
        let (whole, fraction) = duration.components
        return Double(whole) + Double(fraction) / 1e18
    }

    private static func buildRequestBody(
        userText: String, req: AiRequest, enforceZdr: Bool, disableReasoning: Bool
    ) -> Data? {
        // A prompt carrying a {text} placeholder describes the whole request, so the captured text
        // is substituted into it and sent as a single user message. That is the only way a prompt
        // can say where the input sits and how it is fenced off, and fencing it is what stops
        // dictation containing something instruction-shaped from being obeyed. A prompt without a
        // placeholder keeps the other shape: a stable system message, cache breakpoint attached,
        // plus the text as its own message.
        //
        // The nonce is fresh per request, so a prompt fencing its input as <text-{nonce}> gets a
        // delimiter the captured text cannot close early.
        let inlined = AiText.substitute(req.systemPrompt, userText, nonce: AiText.newNonce())

        var messages: [[String: Any]] = []
        if let inlined {
            messages.append(textMessage(role: "user", text: inlined))
        } else {
            messages.append(systemMessage(req.systemPrompt))
            messages.append(textMessage(role: "user", text: userText))
        }

        var body: [String: Any] = ["model": req.model, "messages": messages]
        if enforceZdr && req.provider == .openRouter {
            // Asked for first on every enabled OpenRouter request. When routing cannot satisfy it,
            // the caller retries once with the weaker guarantee below.
            body["provider"] = ["zdr": true]
        } else if deniesDataCollection(req) {
            body["provider"] = ["data_collection": "deny"]
        }
        if disableReasoning {
            // temperature is deliberately absent: the shipped default text model answers a
            // non-default temperature with a non-retryable 400.
            body["reasoning"] = ["enabled": false]
        }
        return try? JSONSerialization.data(withJSONObject: body, options: [])
    }

    /// True when the user asked for zero data retention on OpenRouter. A request that goes out
    /// without the ZDR constraint - because no route offers it - still refuses every provider that
    /// keeps prompts for training. It never falls further than that.
    private static func deniesDataCollection(_ req: AiRequest) -> Bool {
        req.provider == .openRouter && req.useZeroDataRetention
    }

    private static func systemMessage(_ prompt: String) -> [String: Any] {
        // Prompt-cache breakpoint on the (stable) system prompt. Providers that need an explicit
        // breakpoint get one; providers that cache implicitly ignore it harmlessly.
        [
            "role": "system",
            "content": [["type": "text", "text": prompt, "cache_control": ["type": "ephemeral"]]],
        ]
    }

    private static func textMessage(role: String, text: String) -> [String: Any] {
        ["role": role, "content": [["type": "text", "text": text]]]
    }

    // ---- response ----

    static func parseContent(_ responseBody: String) throws -> String {
        guard let data = responseBody.data(using: .utf8),
              let root = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            throw unusable("Malformed API response")
        }
        if let error = root["error"] as? [String: Any], let code = error["code"] as? Int, (400...599).contains(code) {
            // An error envelope served with a 200. Its own code is the real status, so a 402 or a
            // 401 reads as what it is instead of being retried as a hiccup.
            throw AiError(message: "API error: \(code)", statusCode: code, errorBody: responseBody)
        }
        guard let choices = root["choices"] as? [Any], !choices.isEmpty else {
            // PayPerQ serves {"error": ...} with a 200 when its upstream fails, so an absent
            // choices array is an upstream fault rather than a malformed reply. Either way it is
            // the same transient, retryable condition.
            throw unusable("API response missing choices")
        }
        let finish = (choices[0] as? [String: Any])?["finish_reason"] as? String
        // Only known values go to the log. The field is free text from the provider, and the log
        // must never hold text.
        let known = ["stop", "length", "content_filter", "error", "tool_calls"]
        let logged = finish.map { known.contains($0) ? $0 : "other" } ?? "none"
        Log.debug("Finish reason: \(logged)")
        switch finish {
        case "length":
            throw AiError(
                message: "The answer was cut short, so nothing was changed. Try a shorter text.",
                statusCode: AiStatus.answerCutShort)
        case "content_filter":
            throw AiError(
                message: "The provider's content filter stopped the answer, so nothing was changed.",
                statusCode: AiStatus.answerCutShort)
        case "error":
            // The upstream failed mid-answer. What came back is partial; asking again usually
            // clears it.
            throw unusable("The answer stopped with an error")
        default:
            break
        }

        let content = extractMessageText(choices[0])
        if content.isEmpty {
            // Reasoning models sometimes answer with content:null and everything they produced in
            // `reasoning` instead; repeating the request clears it. We deliberately do not read
            // `reasoning` as a substitute - the same field carries the model's scratchpad as often
            // as the finished answer, and typing a scratchpad into the user's text field is worse
            // than one retry.
            throw unusable("API response missing content")
        }
        return content
    }

    private static func extractMessageText(_ choice: Any) -> String {
        guard let choice = choice as? [String: Any],
              let message = choice["message"] as? [String: Any] else { return "" }

        if let text = message["content"] as? String {
            return text.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        if let parts = message["content"] as? [Any] {
            let texts = parts.compactMap { part -> String? in
                guard let part = part as? [String: Any], let text = part["text"] as? String else { return nil }
                let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
                return trimmed.isEmpty ? nil : trimmed
            }
            return texts.joined(separator: "\n").trimmingCharacters(in: .whitespacesAndNewlines)
        }
        // content:null arrives as NSNull and must not stringify to "null" - a reply that would
        // read as success and type the word "null" into the user's field.
        return ""
    }

    private static func unusable(_ message: String) -> AiError {
        AiError(message: message, statusCode: AiStatus.unusableResponse)
    }

    static func parseRetryAfterMs(_ response: HTTPURLResponse) -> Int {
        guard let raw = response.value(forHTTPHeaderField: "Retry-After")?
            .trimmingCharacters(in: .whitespaces), !raw.isEmpty else { return -1 }

        if let seconds = Int(raw) {
            if seconds < 0 { return -1 }
            // Clamped *before* the multiply. Swift traps on integer overflow, so a provider
            // sending an absurd Retry-After would otherwise take the whole agent down - and it
            // would do it after a capture, taking the user's pending clipboard restore with it.
            if seconds >= maxRetryAfterMs / 1000 { return maxRetryAfterMs }
            return min(seconds * 1000, maxRetryAfterMs)
        }
        if let when = httpDateFormatter.date(from: raw) {
            // Same reason, one conversion later: Double -> Int also traps out of range.
            let ms = when.timeIntervalSinceNow * 1000
            if ms <= 0 { return -1 }
            if ms >= Double(maxRetryAfterMs) { return maxRetryAfterMs }
            return Int(ms)
        }
        return -1
    }

    private static let httpDateFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = TimeZone(secondsFromGMT: 0)
        formatter.dateFormat = "EEE, dd MMM yyyy HH:mm:ss 'GMT'"
        return formatter
    }()

    private static func isUnreachable(_ error: URLError) -> Bool {
        switch error.code {
        case .cannotFindHost, .cannotConnectToHost, .dnsLookupFailed,
             .notConnectedToInternet, .internationalRoamingOff, .dataNotAllowed:
            return true
        default:
            return false
        }
    }
}
