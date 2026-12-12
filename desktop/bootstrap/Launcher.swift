import AppKit
import CoreFoundation
import Darwin
import UniformTypeIdentifiers

private enum GameInput: Sendable {
    case decrypted(URL)
    case package(URL, license: URL)
    case imported

    var arguments: [String] {
        switch self {
        case .decrypted(let folder): ["--dump", folder.path]
        case .package(let package, let license):
            ["--pkg", package.path, "--license", license.path, "--download-vita3k"]
        case .imported: []
        }
    }
}

// Process state is owned by the serial queue. Read both pipes concurrently so
// a verbose diagnostic cannot block the runner, and finish only after exit.
private final class BuildRun: @unchecked Sendable {
    private let queue = DispatchQueue(label: "com.gravityport.macos.bootstrap.runner", qos: .utility)
    private let resources: URL
    private let input: GameInput
    private let state: URL
    private var process: Process?
    private var diagnostic: String?

    init(resources: URL, input: GameInput, state: URL) {
        self.resources = resources
        self.input = input
        self.state = state
    }

    func start(
        onStatus: @escaping @MainActor @Sendable (BuildRun, String) -> Void,
        onExit: @escaping @MainActor @Sendable (BuildRun, String?) -> Void
    ) {
        queue.async {
            let task = Process()
            task.executableURL = self.resources.appendingPathComponent("tools/python/bin/python3")
            task.arguments = [
                "-I", "-B", self.resources.appendingPathComponent("build.py").path,
                "--state", self.state.path,
            ] + self.input.arguments
            let stdout = Pipe()
            let stderr = Pipe()
            task.standardInput = FileHandle.nullDevice
            task.standardOutput = stdout
            task.standardError = stderr
            let done = DispatchGroup()
            done.enter()
            task.terminationHandler = { _ in done.leave() }
            do {
                try task.run()
            } catch {
                Self.deliver { onExit(self, "Could not start the build runner: \(error.localizedDescription)") }
                return
            }
            self.process = task
            done.enter()
            DispatchQueue.global(qos: .utility).async {
                Self.readLines(stdout.fileHandleForReading) { status in
                    Self.deliver { onStatus(self, status) }
                }
                done.leave()
            }
            done.enter()
            DispatchQueue.global(qos: .utility).async {
                var firstLine: String?
                Self.readLines(stderr.fileHandleForReading) { line in
                    if firstLine == nil { firstLine = line }
                }
                let diagnostic = firstLine
                self.queue.async {
                    self.diagnostic = diagnostic
                    done.leave()
                }
            }
            done.notify(queue: self.queue) {
                self.process = nil
                let failure: String? = task.terminationReason == .exit && task.terminationStatus == 0
                    ? nil : self.diagnostic ?? "The build runner stopped (status \(task.terminationStatus))."
                Self.deliver { onExit(self, failure) }
            }
        }
    }

    func stop() {
        queue.async {
            if let process = self.process, process.isRunning { process.terminate() }
        }
    }

    private static func deliver(_ body: @escaping @MainActor @Sendable () -> Void) {
        // AppKit runs in modal-panel mode while waiting for a deferred quit.
        RunLoop.main.perform(inModes: [.common, .modalPanel]) {
            MainActor.assumeIsolated { body() }
        }
        CFRunLoopWakeUp(CFRunLoopGetMain())
    }

    private static func readLines(_ file: FileHandle, onLine: (String) -> Void) {
        var line: [UInt8] = []
        func emit() {
            let text = String(decoding: line, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
            if !text.isEmpty { onLine(text) }
            line.removeAll(keepingCapacity: true)
        }
        // FileHandle.read(upToCount:) can wait for the whole buffer or EOF on a pipe.
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            let count = chunk.withUnsafeMutableBytes { Darwin.read(file.fileDescriptor, $0.baseAddress, $0.count) }
            if count < 0 && errno == EINTR { continue }
            if count <= 0 { break }
            let bytes = chunk.prefix(count)
            for byte in bytes {
                if byte == 10 { emit() }
                else if line.count < 4096 { line.append(byte) }
            }
        }
        if !line.isEmpty { emit() }
    }
}

@main
@MainActor
private final class Launcher: NSObject, NSApplicationDelegate {
    private let state = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        .appendingPathComponent("Gravity Rush", isDirectory: true)
    private var rememberedFolder: URL { state.appendingPathComponent("last-dump.txt") }
    private var buildLog: URL { state.appendingPathComponent("build.log") }
    private var importedExecutable: URL { state.appendingPathComponent("imported/eboot.bin.elf") }

    private var dump: URL?
    private var package: URL?
    private var license: URL?
    private var hasImported = false
    private var selectingPackage: Bool { sourceControl.selectedSegment == 0 }
    private var activeRun: BuildRun?
    private var stopping = false
    private var quitting = false
    private var checkingUpdates = false
    private var showCheckResult = false
    private var availableUpdate: ReleaseCheck.Version?

    private static let windowWidth: CGFloat = 570
    private let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: Launcher.windowWidth, height: 500),
        styleMask: [.titled, .closable, .miniaturizable], backing: .buffered, defer: false
    )
    private let folderLabel = NSTextField(labelWithString: "No game folder selected")
    private let packageLabel = NSTextField(labelWithString: "No package selected")
    private let licenseLabel = NSTextField(labelWithString: "No license selected")
    private let folderOptions = NSStackView()
    private let packageOptions = NSStackView()
    private lazy var sourceControl = NSSegmentedControl(
        labels: ["Game Package", "Decrypted Folder"], trackingMode: .selectOne,
        target: self, action: #selector(changeSource)
    )
    private let statusLabel = NSTextField(wrappingLabelWithString: "")
    private let progressBar = NSProgressIndicator()
    private let updateLabel = NSTextField(wrappingLabelWithString: "")
    private lazy var chooseButton = NSButton(title: "Choose Game Folder…", target: self, action: #selector(chooseFolder))
    private lazy var packageButton = NSButton(title: "Choose .pkg…", target: self, action: #selector(choosePackage))
    private lazy var licenseButton = NSButton(title: "Choose License…", target: self, action: #selector(chooseLicense))
    private lazy var importButton = NSButton(title: "Download Vita3K sources and import", target: self, action: #selector(importPackage))
    private lazy var playButton = NSButton(title: "Play", target: self, action: #selector(play))
    private lazy var stopButton = NSButton(title: "Stop", target: self, action: #selector(stop))
    private lazy var logButton = NSButton(title: "Open Build Log", target: self, action: #selector(openBuildLog))
    private lazy var checkButton = NSButton(title: "Check for Updates…", target: self, action: #selector(checkForUpdates))
    private lazy var updateButton = NSButton(title: "View Update…", target: self, action: #selector(viewUpdate))

    static func main() {
        let app = NSApplication.shared
        let launcher = Launcher()
        app.setActivationPolicy(.regular)
        app.delegate = launcher
        withExtendedLifetime(launcher) { app.run() }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        createMenu()
        createWindow()
        if let path = try? String(contentsOf: rememberedFolder, encoding: .utf8) {
            dump = URL(fileURLWithPath: path, isDirectory: true)
            showPath(folderLabel, url: dump, fallback: "No game folder selected")
        }
        refreshImportedGame()
        sourceControl.selectedSegment = hasImported || dump == nil ? 0 : 1
        changeSource()
        window.center()
        window.makeKeyAndOrderFront(nil)
        if #available(macOS 14, *) { NSApp.activate() }
        else { NSApp.activate(ignoringOtherApps: true) }
        fetchUpdates(visible: false)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard activeRun != nil else { return .terminateNow }
        quitting = true
        stop()
        return .terminateLater
    }

    private func createMenu() {
        let menu = NSMenu()
        let appItem = NSMenuItem()
        menu.addItem(appItem)
        let appMenu = NSMenu(title: "Gravity Rush")
        appItem.submenu = appMenu
        let check = appMenu.addItem(withTitle: "Check for Updates…", action: #selector(checkForUpdates), keyEquivalent: "")
        check.target = self
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Quit Gravity Rush", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        NSApp.mainMenu = menu
    }

    private func createWindow() {
        window.title = "Gravity Rush"
        window.isReleasedWhenClosed = false
        let heading = NSTextField(labelWithString: "Gravity Rush")
        heading.font = .systemFont(ofSize: 24, weight: .semibold)
        let instructions = NSTextField(wrappingLabelWithString:
            "Play builds the game locally on first launch and reuses the build when possible.")
        let folderHelp = NSTextField(wrappingLabelWithString:
            "Choose your decrypted PCSA00011 01.01 folder containing Gravite.psarc, args.txt, and eboot.bin.elf.")
        let packageHelp = NSTextField(wrappingLabelWithString:
            "Choose your PCSA00011 .pkg and matching work.bin or 512-byte .rif. Import may download public Vita3K sources for local decryption. Your package and license aren’t uploaded.")
        for label in [instructions, folderHelp, packageHelp] { label.textColor = .secondaryLabelColor }
        for label in [folderLabel, packageLabel, licenseLabel] { label.lineBreakMode = .byTruncatingMiddle }
        statusLabel.maximumNumberOfLines = 3
        progressBar.style = .bar
        progressBar.maxValue = 1
        progressBar.isHidden = true
        updateLabel.maximumNumberOfLines = 2
        updateLabel.textColor = .secondaryLabelColor
        updateLabel.isHidden = true
        updateButton.isHidden = true
        playButton.keyEquivalent = "\r"

        configureOptions(folderOptions, views: [folderHelp, chooseButton, folderLabel])
        configureOptions(packageOptions, views: [
            packageHelp, NSStackView(views: [packageButton, licenseButton]), packageLabel, licenseLabel, importButton,
        ])
        let playRow = NSStackView(views: [playButton, stopButton, logButton])
        let updateRow = NSStackView(views: [checkButton, updateButton])
        let content = window.contentView!
        let stack = NSStackView(views: [
            heading, instructions, sourceControl, folderOptions, packageOptions, playRow, statusLabel, progressBar,
            updateRow, updateLabel,
        ])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 14
        stack.translatesAutoresizingMaskIntoConstraints = false
        content.addSubview(stack)
        let margin: CGFloat = 24
        NSLayoutConstraint.activate([
            stack.topAnchor.constraint(equalTo: content.topAnchor, constant: margin),
            stack.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: margin),
            stack.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -margin),
            stack.bottomAnchor.constraint(lessThanOrEqualTo: content.bottomAnchor, constant: -margin),
        ])
        // Hidden arranged views are detached. Keep width constraints on the
        // labels themselves so the stack can remove and reinsert them.
        let labelWidth = Self.windowWidth - 2 * margin
        progressBar.widthAnchor.constraint(equalToConstant: labelWidth).isActive = true
        for label in [instructions, folderHelp, packageHelp, folderLabel, packageLabel, licenseLabel, statusLabel, updateLabel] {
            label.preferredMaxLayoutWidth = labelWidth
            label.widthAnchor.constraint(equalToConstant: labelWidth).isActive = true
        }
    }

    private func configureOptions(_ options: NSStackView, views: [NSView]) {
        options.orientation = .vertical
        options.alignment = .leading
        options.spacing = 8
        for view in views { options.addArrangedSubview(view) }
    }

    @objc private func changeSource() {
        packageOptions.isHidden = !selectingPackage
        folderOptions.isHidden = selectingPackage
        showSourceStatus()
        refreshControls()
    }

    private func showSourceStatus() {
        if selectingPackage {
            if hasImported { setStatus("Ready to play the imported game.") }
            else if package != nil && license != nil { setStatus("Ready to import.") }
            else { setStatus("Choose your game package and matching license to get started.") }
        } else {
            setStatus(dump == nil ? "Select your game folder to get started." : "Ready to play.")
        }
    }

    @objc private func chooseFolder() {
        selectInput(title: "Choose Game Folder", directory: dump, folders: true) { [weak self] folder in
            guard let self else { return }
            self.dump = folder
            self.showPath(self.folderLabel, url: folder, fallback: "No game folder selected")
            self.showSourceStatus()
            do {
                try FileManager.default.createDirectory(at: self.state, withIntermediateDirectories: true,
                                                        attributes: [.posixPermissions: 0o700])
                try Data(folder.path.utf8).write(to: self.rememberedFolder, options: .atomic)
                try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: self.rememberedFolder.path)
            } catch {
                self.setStatus("Could not remember the game folder: \(error.localizedDescription)", error: true)
            }
            self.refreshControls()
        }
    }

    @objc private func choosePackage() {
        selectInput(title: "Choose Game Package", extensions: ["pkg"]) { [weak self] package in
            guard let self else { return }
            self.package = package
            self.showPath(self.packageLabel, url: package, fallback: "No package selected")
            self.showSourceStatus()
            self.refreshControls()
        }
    }

    @objc private func chooseLicense() {
        selectInput(title: "Choose work.bin or .rif", extensions: ["bin", "rif"]) { [weak self] license in
            guard let self else { return }
            self.license = license
            self.showPath(self.licenseLabel, url: license, fallback: "No license selected")
            self.showSourceStatus()
            self.refreshControls()
        }
    }

    private func selectInput(
        title: String, directory: URL? = nil, folders: Bool = false, extensions: [String] = [],
        onSelection: @escaping (URL) -> Void
    ) {
        guard activeRun == nil, window.attachedSheet == nil else { return }
        let panel = NSOpenPanel()
        panel.title = title
        panel.prompt = "Choose"
        panel.canChooseFiles = !folders
        panel.canChooseDirectories = folders
        panel.treatsFilePackagesAsDirectories = true
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = extensions.compactMap { UTType(filenameExtension: $0, conformingTo: .data) }
        panel.directoryURL = directory
        panel.beginSheetModal(for: window) { result in
            if result == .OK, let url = panel.url { onSelection(url) }
        }
    }

    private func showPath(_ label: NSTextField, url: URL?, fallback: String) {
        let path = url?.path
        label.stringValue = path ?? fallback
        label.toolTip = path
    }

    @objc private func play() {
        if selectingPackage {
            guard hasImported else { return }
            start(.imported, status: "Preparing to play…")
        } else if let dump {
            start(.decrypted(dump), status: "Preparing to play…")
        }
    }

    @objc private func importPackage() {
        guard selectingPackage, let package, let license else { return }
        start(.package(package, license: license), status: "Preparing to import…")
    }

    private func start(_ input: GameInput, status: String) {
        guard !quitting, activeRun == nil, window.attachedSheet == nil else { return }
        guard let resources = Bundle.main.resourceURL else {
            setStatus("The app’s resources are missing. Replace the app with a complete copy.", error: true)
            return
        }
        let run = BuildRun(resources: resources, input: input, state: state)
        activeRun = run
        setStatus(status)
        showProgress(nil)
        refreshControls()
        run.start(onStatus: { [weak self] run, status in
            guard let self, self.activeRun === run, !self.stopping else { return }
            self.showBuildStatus(status)
            self.refreshControls()
        }, onExit: { [weak self] run, failure in
            guard let self, self.activeRun === run else { return }
            self.activeRun = nil
            self.progressBar.stopAnimation(nil)
            self.progressBar.isHidden = true
            if self.quitting {
                NSApp.reply(toApplicationShouldTerminate: true)
                return
            }
            if self.stopping { self.setStatus("Stopped.") }
            else if let failure { self.setStatus(failure, error: true) }
            else { self.setStatus("Game closed.") }
            self.stopping = false
            self.refreshImportedGame()
            if self.hasImported, case .package = input {
                self.package = nil
                self.license = nil
                self.showPath(self.packageLabel, url: nil, fallback: "No package selected")
                self.showPath(self.licenseLabel, url: nil, fallback: "No license selected")
            }
            self.refreshControls()
        })
    }

    @objc private func stop() {
        guard let activeRun, !stopping else { return }
        stopping = true
        setStatus("Stopping…")
        showProgress(nil)
        refreshControls()
        activeRun.stop()
    }

    private func showBuildStatus(_ update: String) {
        // Worker lines are either plain status text or completed<TAB>total<TAB>title.
        let fields = update.split(separator: "\t", maxSplits: 2)
        if fields.count == 3, let completed = Int(fields[0]), let total = Int(fields[1]),
           total > 0, completed >= 0, completed <= total {
            setStatus(String(fields[2]))
            showProgress(Double(completed) / Double(total))
        } else {
            setStatus(update)
            showProgress(nil)
        }
    }

    private func showProgress(_ fraction: Double?) {
        progressBar.isHidden = false
        if let fraction {
            if progressBar.isIndeterminate { progressBar.stopAnimation(nil) }
            progressBar.isIndeterminate = false
            progressBar.doubleValue = fraction
        } else {
            progressBar.isIndeterminate = true
            progressBar.startAnimation(nil)
        }
    }

    private func setStatus(_ message: String, error: Bool = false) {
        statusLabel.stringValue = message
        statusLabel.toolTip = message
        statusLabel.textColor = error ? .systemRed : .labelColor
    }

    private func refreshImportedGame() {
        hasImported = FileManager.default.fileExists(atPath: importedExecutable.path)
    }

    private func refreshControls() {
        let idle = activeRun == nil
        sourceControl.isEnabled = idle
        chooseButton.isEnabled = idle
        packageButton.isEnabled = idle && !hasImported
        licenseButton.isEnabled = idle && !hasImported
        importButton.isEnabled = idle && !hasImported && selectingPackage && package != nil && license != nil
        playButton.isEnabled = idle && (selectingPackage ? hasImported : dump != nil)
        stopButton.isEnabled = !idle && !stopping
        logButton.isEnabled = FileManager.default.fileExists(atPath: buildLog.path)
    }

    @objc private func openBuildLog() {
        if !NSWorkspace.shared.open(buildLog) {
            setStatus("Could not open the build log at \(buildLog.path).", error: true)
            refreshControls()
        }
    }

    @objc private func checkForUpdates() { fetchUpdates(visible: true) }

    private func fetchUpdates(visible: Bool) {
        if visible {
            showCheckResult = true
            setUpdateStatus("Checking for updates…")
        }
        guard !checkingUpdates else { return }
        checkingUpdates = true
        let installedVersion = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        Task { [weak self] in
            let result = await Task.detached(priority: .utility) {
                try await ReleaseCheck.check(installedVersion: installedVersion)
            }.result
            guard let self else { return }
            self.checkingUpdates = false
            switch result {
            case .success(let update):
                self.availableUpdate = update
                self.updateButton.isHidden = update == nil
                if let update {
                    self.updateButton.title = "View Update \(update)…"
                }
                if self.showCheckResult {
                    self.setUpdateStatus(update.map { "Gravity Rush \($0) is available." } ?? "Gravity Rush is up to date.")
                }
            case .failure(let error):
                if self.showCheckResult {
                    self.setUpdateStatus("Could not check for updates: \(error.localizedDescription)")
                }
            }
            self.showCheckResult = false
        }
    }

    private func setUpdateStatus(_ message: String) {
        updateLabel.stringValue = message
        updateLabel.toolTip = message
        updateLabel.isHidden = false
    }

    @objc private func viewUpdate() {
        guard let availableUpdate else { return }
        if !NSWorkspace.shared.open(availableUpdate.releaseURL) {
            setUpdateStatus("Could not open the GitHub release page.")
        }
    }
}
