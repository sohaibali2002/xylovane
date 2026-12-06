// XylovaneKit: the Swift face of the Xylovane engine.
//
// Every type here is a value type or an owning handle; nothing is copied out of
// the engine's memory unless the caller asks for an Array. Curves are handed
// back as UnsafeBufferPointer views into mmapped columns or bridge-owned
// results, which is what lets the Metal renderer upload them without a pass
// over the data.
//
// Threading: one dataset runs one backtest or one sweep at a time, because the
// bridge keeps the last run's curve and the last sweep's results in process
// globals. XylovaneDataset documents that and the app respects it.

import CXylovaneBridge

/// The package version, independent of the engine's own version string.
public let xylovaneKitVersion = "0.4.0"

/// The engine version the linked bridge reports.
public var xylovaneEngineVersion: String {
    String(cString: xylovane_bridge.bridge_version())
}

/// Errors surfaced to Swift. Every one carries the engine's own message when
/// the engine produced one; nothing is invented or swallowed.
public enum XylovaneError: Error, CustomStringConvertible, Sendable {
    /// The bridge returned a non-ok status. `message` is its last_error string.
    case engine(status: Int32, message: String)
    /// A strategy program the engine would reject before running it.
    case invalidProgram(String)
    /// A range or parameter that is not usable (empty grid, rows < 2, ...).
    case invalidArgument(String)
    /// Use of a dataset handle after close().
    case datasetClosed

    public var description: String {
        switch self {
        case let .engine(status, message):
            return "xylovane status \(status): \(message)"
        case let .invalidProgram(reason):
            return "invalid strategy program: \(reason)"
        case let .invalidArgument(reason):
            return "invalid argument: \(reason)"
        case .datasetClosed:
            return "the dataset has been closed"
        }
    }
}

extension XylovaneError {
    /// Map a bridge status plus its last-error text into a Swift error.
    static func check(_ status: xylovane_bridge.Status) throws {
        guard status != .ok else { return }
        let message = String(cString: xylovane_bridge.last_error_message())
        throw XylovaneError.engine(status: status.rawValue,
                                   message: message.isEmpty ? "no message" : message)
    }
}

/// Run status of the most recent run, mirrored as a Swift enum so the UI can
/// switch on it instead of comparing integers.
public enum RunStatus: Int32, Sendable {
    case ok = 0
    case emptyDataset = 1
    case unknownSchema = 2
    case outOfMemory = 3
    case invalidConfig = 4
    case invariantsViolated = 5
    case other = -1

    init(raw: Int32) {
        self = RunStatus(rawValue: raw) ?? .other
    }
}
