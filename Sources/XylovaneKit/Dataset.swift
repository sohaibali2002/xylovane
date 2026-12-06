// Dataset handling: open a .xylovane file (memory-mapped, zero copy) or
// generate one on device, then read its columns as buffer views.
//
// One dataset runs one backtest or one sweep at a time. The bridge keeps the
// last run's curve in process globals, so two concurrent runs would race for
// the same storage; the app serialises its runs and this type does not pretend
// otherwise.

import CXylovaneBridge
import Foundation

/// A price column of a bars dataset. The index is the column's position in the
/// price role, which is fixed by the file format: open, high, low, close,
/// volume. A ticks dataset has no OHLC, only a trade price at index 0.
public enum PriceColumn: Int32, Sendable, CaseIterable {
    case open = 0
    case high = 1
    case low = 2
    case close = 3
    case volume = 4
}

/// Synthetic bars written by the engine's generator.
public struct BarsGenerationSettings: Sendable {
    public var startPrice: Double = 100
    public var annualDrift: Double = 0.08
    public var annualVol: Double = 0.22
    public var volOfVol: Double = 0.35
    public var baseVolume: Double = 5_000
    public var tickSize: Double = 0.01
    public var barIntervalNanoseconds: Int64 = 60_000_000_000
    public var substeps: UInt32 = 4
    public var threads: UInt32 = 0
    public var seed: UInt64 = 0x5EED

    public init() {}
}

/// An open dataset. Holds the mapping; nothing is copied to Swift memory.
public final class XylovaneDataset: @unchecked Sendable {
    private var handle: xylovane_bridge.DatasetHandle
    private var closed = false

    /// Open an existing `.xylovane` file.
    public init(contentsOf url: URL) throws {
        var opened = xylovane_bridge.DatasetHandle()
        try XylovaneError.check(xylovane_bridge.open_dataset(url.path, &opened))
        handle = opened
    }

    private init(openHandle: xylovane_bridge.DatasetHandle) {
        handle = openHandle
    }

    deinit {
        if !closed {
            var copy = handle
            xylovane_bridge.close_dataset(&copy)
        }
    }

    /// Generate synthetic bars into `url` and open them. Blocking: the
    /// generator streams progress into the bridge counters while it runs.
    public static func generateBars(at url: URL,
                                    rows: Int,
                                    settings: BarsGenerationSettings = .init()) throws
        -> XylovaneDataset {
        if rows < 2 {
            throw XylovaneError.invalidArgument("a dataset needs at least 2 rows")
        }
        var params = xylovane_bridge.default_bar_gen_params()
        params.start_price = settings.startPrice
        params.annual_drift = settings.annualDrift
        params.annual_vol = settings.annualVol
        params.vol_of_vol = settings.volOfVol
        params.base_volume = settings.baseVolume
        params.tick_size = settings.tickSize
        params.bar_interval_ns = settings.barIntervalNanoseconds
        params.substeps = settings.substeps
        params.threads = settings.threads
        params.seed = settings.seed
        try XylovaneError.check(
            xylovane_bridge.generate_bars(url.path, Int64(rows), &params))
        return try XylovaneDataset(contentsOf: url)
    }

    /// Release the mapping. Any buffer view handed out earlier becomes invalid,
    /// which is why the app closes a dataset only after it drops its charts.
    public func close() {
        guard !closed else { return }
        closed = true
        xylovane_bridge.close_dataset(&handle)
    }

    public var rowCount: Int {
        Int(xylovane_bridge.dataset_row_count(&handle))
    }

    public var columnCount: Int {
        Int(xylovane_bridge.dataset_column_count(&handle))
    }

    public var mappedBytes: Int {
        Int(xylovane_bridge.dataset_mapped_bytes(&handle))
    }

    /// Whether every column's CRC still matches the file header.
    public var checksumsValid: Bool {
        xylovane_bridge.dataset_verify_checksums(&handle)
    }

    /// A zero-copy view of a column. The buffer points into the mapping.
    public func column(_ column: PriceColumn) -> UnsafeBufferPointer<Double> {
        let view = xylovane_bridge.dataset_column_by_role(
            &handle, xylovane_bridge.ColumnRole.price, column.rawValue)
        guard let data = view.data else { return UnsafeBufferPointer(start: nil, count: 0) }
        return UnsafeBufferPointer(start: data.assumingMemoryBound(to: Double.self),
                                   count: Int(view.count))
    }

    /// Copy a column into a Swift array, for code that cannot hold a view.
    public func columnArray(_ column: PriceColumn) -> [Double] {
        let view = self.column(column)
        return Array(view)
    }

    /// A copy of the handle for a call. The bridge takes a pointer to it, so
    /// callers keep the copy in a local and pass `&local`; the underlying
    /// mapping is owned by this object either way. The comment keeps the
    /// documented lifetime rule (mapping lives until close()).
    var rawHandle: xylovane_bridge.DatasetHandle { handle }

    func requireOpen() throws {
        if closed { throw XylovaneError.datasetClosed }
    }
}
