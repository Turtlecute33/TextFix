// SPDX-License-Identifier: GPL-3.0-only
import Foundation

struct AiError: Error {
    let message: String
    var statusCode: Int = -1
    var retryAfterMs: Int = -1
    var errorBody: String = ""
}

/// Without this, interpolating an AiError reflects every stored property - including `errorBody`,
/// which is the provider's raw reply. Those bodies routinely carry an account or organisation
/// identifier, and one `Log.warn("\(error)")` is all it takes to put it on disk. The body is kept
/// because the routing rules have to read it; it is simply never the thing that gets printed.
extension AiError: CustomStringConvertible {
    var description: String {
        statusCode > 0 ? "\(message) (HTTP \(statusCode))" : message
    }
}

extension AiError: LocalizedError {
    var errorDescription: String? { description }
}

enum AiStatus {
    /// "HTTP 200 with a body we cannot use" - unparseable JSON, an {"error": ...} envelope served
    /// with a 200 (PayPerQ does this when its upstream fails), no choices, or an assistant message
    /// whose content is empty because the model spent the whole completion on reasoning tokens.
    /// Retryable, and deliberately not a real HTTP status so nothing can collide with it.
    static let unusableResponse = -2

    /// "HTTP 200, but the answer stopped early" - finish_reason length or content_filter. Pasting
    /// it would replace the user's whole text with the first part of it, and asking again gets the
    /// same answer, so it is neither used nor retried.
    static let answerCutShort = -3

    /// 520 to 524 are errors of the Cloudflare edge in front of the provider. They clear in a moment.
    private static let retryable: Set<Int> = [
        408, 425, 429, 500, 502, 503, 504, 520, 521, 522, 523, 524, unusableResponse,
    ]

    static func isRetryable(_ statusCode: Int) -> Bool { retryable.contains(statusCode) }
}

enum AiText {
    /// Strips control characters and the narrow set of invisible marks that corrupt host editors,
    /// but keeps U+200D (ZWJ) so emoji sequences survive, U+200C (ZWNJ) and the LRM / RLM marks
    /// because Persian, Kurdish, several Indic scripts and mixed right-to-left text are spelled
    /// with them, and newline / carriage return / tab so the model's line breaks survive -
    /// otherwise "end.\nNext" collapses to "end.Next", losing both the break and the space after
    /// the punctuation.
    ///
    /// Nothing is cut to length here. An answer too long to paste is refused by the caller, never
    /// shortened: a cut answer pasted over the user's text deletes the end of it.
    static func sanitize(_ raw: String) -> String {
        var out = String.UnicodeScalarView()
        out.reserveCapacity(raw.unicodeScalars.count)
        for scalar in raw.unicodeScalars where !isStripped(scalar) {
            out.append(scalar)
        }
        return String(out).trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// The longest answer worth pasting for a text of this length, in UTF-16 code units like every
    /// other length in config.json. A fix or a rewrite comes back about as long as what went in;
    /// an answer more than twice that long is a model that went off on its own, and it is refused
    /// rather than typed over the user's text.
    static func outputLimit(inputLength: Int) -> Int { max(10_000, inputLength * 2) }

    /// Puts the captured text's own leading and trailing whitespace back around the answer. The
    /// answer is trimmed, but the capture often is not: a double-clicked word carries its space,
    /// a triple-clicked paragraph its line break. Without this the next word or paragraph joins
    /// onto the fixed text.
    static func keepEdgeWhitespace(original: String, answer: String) -> String {
        let scalars = original.unicodeScalars
        guard let first = scalars.firstIndex(where: { !$0.properties.isWhitespace }),
              let last = scalars.lastIndex(where: { !$0.properties.isWhitespace }) else { return answer }
        let leading = String(scalars[scalars.startIndex..<first])
        let trailing = String(scalars[scalars.index(after: last)...])
        return leading + answer + trailing
    }

    /// Recognised placeholders for the captured text inside a prompt. {text} is the documented
    /// one; the other spellings are accepted because they are what people naturally type.
    private static let placeholders = ["{text}", "{paste here}", "{paste}"]

    /// The token a prompt uses to ask for the per-request fence nonce.
    private static let nonceToken = "{nonce}"

    /// A value the captured text cannot contain, because it did not exist when the text was
    /// captured.
    ///
    /// A prompt that fences its input in a fixed tag is only fencing it by convention: text that
    /// happens to contain the closing tag - pasted markup, a quoted example, or something written
    /// to do exactly this - closes the fence early and everything after it reads as prompt rather
    /// than as input. Naming the fence with a fresh nonce on every request makes the boundary
    /// something the input cannot forge.
    static func newNonce() -> String {
        String(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8)).lowercased()
    }

    /// Substitutes the captured text into a prompt that asks for it by placeholder, or returns nil
    /// when the prompt has no placeholder. A prompt with one describes the entire request -
    /// including how the input is delimited - so the caller sends it as a single message instead
    /// of a system prompt plus a separate text message.
    ///
    /// The nonce is expanded into the prompt first and the text second, so a captured text that
    /// itself contains "{nonce}" is left alone rather than being handed the real value.
    static func substitute(_ prompt: String, _ text: String, nonce: String) -> String? {
        for token in placeholders where prompt.range(of: token, options: .caseInsensitive) != nil {
            let fenced = prompt.replacingOccurrences(
                of: nonceToken, with: nonce, options: .caseInsensitive)
            return fenced.replacingOccurrences(of: token, with: text, options: .caseInsensitive)
        }
        return nil
    }

    /// Strips a wrapping tag pair that a model echoed back, which happens when the prompt uses
    /// tags to delimit the input. Only a tag the prompt itself fences with is stripped - its
    /// literal name, or a name that the {nonce} expanded into - and only when a matching pair sits
    /// at both ends, so text that legitimately starts and ends with markup survives untouched.
    static func unwrap(_ raw: String, prompt: String) -> String {
        // Sanitize, not only trim: an invisible mark at an edge (a byte order mark, a zero width
        // space) would hide the fence, and the tags would then be pasted.
        let text = sanitize(raw)
        guard text.count >= 7, text.first == "<" else { return raw }
        guard let close = text.firstIndex(of: ">") else { return raw }
        // Digits and hyphens are allowed after the first letter so a nonce-named fence
        // (<text-a3f9c1b2>) is recognised the same way a plain <text> is.
        let name = text[text.index(after: text.startIndex)..<close]
        guard let first = name.first, first.isASCII, first.isLetter else { return raw }
        guard name.allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "-") }) else { return raw }
        guard isPromptFence(String(name), prompt: prompt) else { return raw }
        let closingTag = "</\(name)>"
        guard text.lowercased().hasSuffix(closingTag.lowercased()) else { return raw }
        let body = text[text.index(after: close)..<text.index(text.endIndex, offsetBy: -closingTag.count)]
        return body.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private static func isPromptFence(_ name: String, prompt: String) -> Bool {
        if prompt.range(of: "<\(name)>", options: .caseInsensitive) != nil { return true }
        guard let dash = name.lastIndex(of: "-"), dash > name.startIndex else { return false }
        let base = name[...dash]
        // Only the shape of a nonce, eight hex digits. Markup such as <text-area> stays.
        let nonce = name[name.index(after: dash)...]
        guard nonce.count == 8, nonce.allSatisfy(\.isHexDigit) else { return false }
        return prompt.range(of: "<\(base)\(nonceToken)>", options: .caseInsensitive) != nil
    }

    private static func isStripped(_ scalar: Unicode.Scalar) -> Bool {
        // Written as code points rather than escapes so the intent survives a copy-paste: 9 tab,
        // 10 line feed, 13 carriage return are the three controls the model is allowed to use.
        switch scalar.value {
        case 9, 10, 13: return false
        case 0x00...0x1F, 0x7F...0x9F: return true
        case 0x200B: return true           // zero width space (ZWNJ, ZWJ, LRM and RLM are kept)
        case 0x202A...0x202E: return true  // bidi embedding / override
        case 0x2066...0x2069: return true  // bidi isolates
        case 0xFEFF: return true           // byte order mark
        default: return false
        }
    }
}

enum AiErrors {
    /// Turns the handful of provider statuses that mean something specific into an instruction the
    /// user can act on. Deliberately narrow: 403 is not mapped, because on OpenRouter it means the
    /// request was refused by moderation rather than that the credentials are bad, and confidently
    /// sending the user to check their API key would be worse than an opaque number.
    static func actionable(_ statusCode: Int) -> String? {
        switch statusCode {
        case 401: return "API key refused. Check it in TextFix settings."
        case 402: return "Your provider account is out of credit."
        case 404: return "That model was not found on this provider."
        default: return nil
        }
    }

    static func userFacing(_ error: Error, fallback: String) -> String {
        if error is CancellationError { return "Cancelled." }
        if let ai = error as? AiError {
            if ai.statusCode == 429 || ai.statusCode == 503 {
                return "Provider is rate limiting. Try again in a moment."
            }
            // The message names the parse step that failed, which tells the user nothing.
            if ai.statusCode == AiStatus.unusableResponse { return "The provider returned an unusable response." }
            // OpenRouter answers a slug that it does not know with 400, not with 404.
            if ai.statusCode == 400, ai.errorBody.lowercased().contains("not a valid model") {
                return actionable(404) ?? fallback
            }
            if let actionable = actionable(ai.statusCode) { return actionable }
            if !ai.message.trimmingCharacters(in: .whitespaces).isEmpty { return scrub(ai.message) }
        }
        if let urlError = error as? URLError {
            switch urlError.code {
            case .notConnectedToInternet, .networkConnectionLost: return "No connection."
            case .timedOut: return "Request timed out."
            case .cannotFindHost, .cannotConnectToHost, .dnsLookupFailed:
                return "Could not reach the provider."
            case .cancelled: return "Cancelled."
            default: break
            }
        }
        return fallback
    }

    /// Removes anything key-shaped from a message before it can reach the screen or the log. The
    /// underlying error text is never surfaced raw for exactly this reason.
    static func scrub(_ message: String) -> String {
        var result = replaceAfter(message, "Bearer ", "Bearer ***")
        result = replaceAfter(result, "sk-or-v1-", "sk-or-v1-***")
        result = replaceAfter(result, "api_key", "api_key ***")
        result = replaceAfter(result, "api-key", "api-key ***")
        return result
    }

    private static func replaceAfter(_ haystack: String, _ needle: String, _ replacement: String) -> String {
        guard let range = haystack.range(of: needle, options: .caseInsensitive) else { return haystack }
        var end = range.upperBound
        while end < haystack.endIndex {
            let c = haystack[end]
            if c.isWhitespace || c == "," || c == "}" || c == "\"" { break }
            end = haystack.index(after: end)
        }
        return String(haystack[haystack.startIndex..<range.lowerBound]) + replacement + String(haystack[end...])
    }
}

/// Routing facts learned the expensive way, remembered briefly so the next request does not repeat
/// a doomed attempt. Deliberately short-lived rather than process-lifetime: the agent runs for
/// days, and both conditions recover - a ZDR route that was momentarily down comes back, and a
/// floating ~author/model-latest alias can resolve to a different endpoint tomorrow. Caching
/// either verdict forever would silently and permanently downgrade the request.
final class RouteFacts {
    static let shared = RouteFacts()

    // A monotonic clock: if the system clock goes back, a fact must not stay longer than 30 minutes.
    private let ttl: Duration = .seconds(30 * 60)
    private let lock = NSLock()
    private var zdrUnavailableSince: [String: ContinuousClock.Instant] = [:]
    private var reasoningRejectedSince: [String: ContinuousClock.Instant] = [:]

    func markZdrUnavailable(_ model: String) {
        lock.locked { zdrUnavailableSince[model] = .now }
    }

    func isZdrKnownUnavailable(_ model: String) -> Bool {
        lock.locked {
            guard let since = zdrUnavailableSince[model] else { return false }
            if since.duration(to: .now) < ttl { return true }
            zdrUnavailableSince.removeValue(forKey: model)
            return false
        }
    }

    func markReasoningControlRejected(_ model: String) {
        lock.locked { reasoningRejectedSince[model] = .now }
    }

    func isReasoningControlKnownRejected(_ model: String) -> Bool {
        lock.locked {
            guard let since = reasoningRejectedSince[model] else { return false }
            if since.duration(to: .now) < ttl { return true }
            reasoningRejectedSince.removeValue(forKey: model)
            return false
        }
    }

    /// True when the provider refused the request *because* we asked it not to reason. A few
    /// routes treat reasoning as mandatory and answer 400 instead of ignoring the field. Narrow on
    /// purpose: a generic 400 must not be read as a reasoning complaint, or a malformed request
    /// would be retried untuned forever and the real error hidden.
    static func isReasoningControlRejected(_ statusCode: Int, _ errorBody: String) -> Bool {
        guard statusCode == 400 || statusCode == 422 else { return false }
        let body = errorBody.lowercased()
        guard body.contains("reasoning") || body.contains("thinking") else { return false }
        return body.contains("cannot be disabled")
            || body.contains("can't be disabled")
            || body.contains("must be enabled")
            || body.contains("is mandatory")
            || body.contains("does not support")
            || body.contains("not supported")
            || body.contains("unsupported")
    }

    static func isZdrRouteUnavailable(_ statusCode: Int, _ errorBody: String) -> Bool {
        guard [400, 404, 409, 422].contains(statusCode) else { return false }
        let body = errorBody.lowercased()
        return body.contains("zdr")
            || body.contains("zero data")
            || body.contains("data retention")
            || body.contains("no endpoint")
    }

    /// Whether a ZDR refusal is specific enough to *remember*. isZdrRouteUnavailable deliberately
    /// also matches a bare "no endpoint", because that is what OpenRouter answers when a model has
    /// no route satisfying the constraint - but it is equally what it answers when a provider is
    /// momentarily down. Caching the latter for half an hour would silently take a user off zero
    /// data retention because of a transient outage, so only a body that actually mentions
    /// retention may set the cache. The fallback for this request happens either way; only the
    /// memory of it is gated.
    static func isZdrVerdictCacheable(_ statusCode: Int, _ errorBody: String) -> Bool {
        guard isZdrRouteUnavailable(statusCode, errorBody) else { return false }
        let body = errorBody.lowercased()
        return body.contains("zdr")
            || body.contains("zero data")
            || body.contains("data retention")
            || body.contains("data policy")
    }
}
