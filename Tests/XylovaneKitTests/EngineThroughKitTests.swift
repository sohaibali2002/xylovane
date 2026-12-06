// A second, tiny test written with swift-testing rather than XCTest.
//
// Why both: `swift test` runs two frameworks, and this package is used from
// Swift 6 where swift-testing is the default style. Running the same engine
// through both proves the module map and the C++ interop work from either.
import Foundation
import Testing
import XylovaneKit

@Suite("Engine through the Swift wrapper")
struct EngineThroughKitTests {
    @Test("a generated dataset reports its rows and checksums")
    func generatedDataset() throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("xylovane-swift-testing-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }

        var settings = BarsGenerationSettings()
        settings.threads = 1
        settings.seed = 5
        let dataset = try XylovaneDataset.generateBars(
            at: directory.appendingPathComponent("bars.xylovane"), rows: 3_000, settings: settings)

        #expect(dataset.rowCount == 3_000)
        #expect(dataset.checksumsValid)
        #expect(dataset.column(.close).count == 3_000)
    }

    @Test("an EMA cross program runs and produces fills")
    func emaCrossRuns() throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("xylovane-swift-testing-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }

        var settings = BarsGenerationSettings()
        settings.threads = 1
        let dataset = try XylovaneDataset.generateBars(
            at: directory.appendingPathComponent("bars.xylovane"), rows: 8_000, settings: settings)
        let report = try dataset.run(try StrategyProgram.emaCross(fast: 6, slow: 24))

        #expect(report.status == .ok)
        #expect(report.fills > 0)
        #expect(report.invariantViolations == 0)
    }
}
