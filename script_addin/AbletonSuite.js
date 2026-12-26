// AbletonSuite.js — Directory Opus 13 Script Add-in (Windows Active Scripting JScript / ES5)
// Author: Berkeley Goodloe (https://github.com/HedleyLamaar/dopus-ableton-suite)
// Platform: Windows 10 / 11 (x64 only). License: AS-IS Use Policy — see LICENSE.md.
// Companions the native C++20 DOpus Sound Editor for Ableton Viewer DLL and ableton_cli.exe helper.
//
// Features:
//   - Custom sortable multi-columns (SQLite WAL cached via ableton_cli.exe, zero UI blocking):
//       BPM, Key / Camelot, Integrated LUFS, Peak dBFS, Rate / Bit Depth, .asd Sidecar, .als Set Info
//   - Automatic .asd sidecar sync on rename (OnFileOperationComplete)
//   - Commands: AbletonSlice, AbletonAnalyzeFolder, AbletonCopyWithAsd,
//               AbletonMoveWithAsd, AbletonDeleteWithAsd, AbletonCleanOrphanAsd

function OnInit(initData) {
    initData.name = "DOpus Sound Editor for Ableton";
    initData.version = "1.0.0";
    initData.copyright = "Berkeley Goodloe";
    initData.url = "https://github.com/HedleyLamaar/dopus-ableton-suite";
    initData.desc = "SQLite-cached BPM, Key/Camelot, LUFS, Peak, Format, .asd status, .als info columns, .asd sidecar sync, batch silence slicing, auto-tag BPM/Key metadata, and Key/BPM smart-rename (Windows x64).";
    initData.default_enable = true;
    initData.min_version = "13.0";

    initData.config_desc = DOpus.Create.Map();
    initData.config.AutoRenameAsd = true;
    initData.config_desc("AutoRenameAsd") = "Automatically rename paired .asd sidecar files when an audio file is renamed.";

    initData.config.AutoAnalyzeOnBrowse = true;
    initData.config_desc("AutoAnalyzeOnBrowse") = "Automatically run ableton_cli.exe analyze-dir in the background for uncached folders.";

    initData.config.AutoSaveBpmKeyMetadata = false;
    initData.config_desc("AutoSaveBpmKeyMetadata") = "Losslessly save detected BPM & Key tags into WAV/AIFF/MP3/FLAC metadata during background analysis.";

    initData.config.DefaultSliceThresholdDb = "-48";
    initData.config_desc("DefaultSliceThresholdDb") = "Default silence threshold (dBFS) for AbletonSlice.";

    initData.config.DefaultSliceMinSilenceMs = "150";
    initData.config_desc("DefaultSliceMinSilenceMs") = "Default minimum silence gap (ms) for AbletonSlice.";

    initData.config.RenameIncludeCamelot = false;
    initData.config_desc("RenameIncludeCamelot") = "Include Camelot key code (e.g. [128bpm Am 8A]) when running AbletonRenameWithKeyBpm.";
}

function OnAddColumns(addColData) {
    var col = addColData.AddColumn();
    col.name = "AbletonBPM";
    col.method = "OnAbletonColumn";
    col.label = "BPM (Live)";
    col.header = "BPM";
    col.justify = "right";
    col.autogroup = true;
    col.autorefresh = 1;
    col.multicol = true;
    col.type = "double";
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonKey";
    col.method = "OnAbletonColumn";
    col.label = "Key / Camelot";
    col.header = "Key";
    col.justify = "left";
    col.autogroup = true;
    col.autorefresh = 1;
    col.multicol = true;
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonLUFS";
    col.method = "OnAbletonColumn";
    col.label = "LUFS (Int)";
    col.header = "LUFS";
    col.justify = "right";
    col.autorefresh = 1;
    col.multicol = true;
    col.type = "double";
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonPeak";
    col.method = "OnAbletonColumn";
    col.label = "Peak (dBFS)";
    col.header = "Peak";
    col.justify = "right";
    col.autorefresh = 1;
    col.multicol = true;
    col.type = "double";
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonFormat";
    col.method = "OnAbletonColumn";
    col.label = "Rate / Depth";
    col.header = "Audio Format";
    col.justify = "left";
    col.autorefresh = 1;
    col.multicol = true;
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonAsd";
    col.method = "OnAbletonColumn";
    col.label = ".asd Sidecar";
    col.header = ".asd";
    col.justify = "center";
    col.autogroup = true;
    col.autorefresh = 1;
    col.multicol = true;
    col.category = "Ableton Live";

    col = addColData.AddColumn();
    col.name = "AbletonAlsInfo";
    col.method = "OnAbletonColumn";
    col.label = ".als Set Info";
    col.header = ".als Info";
    col.justify = "left";
    col.autorefresh = 1;
    col.multicol = true;
    col.category = "Ableton Live";
}

function OnAddCommands(addCmdData) {
    var cmd;

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonSlice";
    cmd.method = "OnCmdSlice";
    cmd.desc = "Batch-slice selected audio files by silence into numbered 24-bit WAV slices.";
    cmd.label = "Ableton: Slice by Silence";
    cmd.template = "THRESHOLD/O,MINSILENCE/O,MINSLICE/O,PAD/O,NOUI/S";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonAnalyzeFolder";
    cmd.method = "OnCmdAnalyzeFolder";
    cmd.desc = "Analyze all audio and .als files in the current folder into the SQLite cache and refresh columns.";
    cmd.label = "Ableton: Analyze Folder";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonCopyWithAsd";
    cmd.method = "OnCmdCopyWithAsd";
    cmd.desc = "Copy selected files along with their paired .asd sidecar files.";
    cmd.label = "Ableton: Copy with .asd";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonMoveWithAsd";
    cmd.method = "OnCmdMoveWithAsd";
    cmd.desc = "Move selected files along with their paired .asd sidecar files.";
    cmd.label = "Ableton: Move with .asd";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonDeleteWithAsd";
    cmd.method = "OnCmdDeleteWithAsd";
    cmd.desc = "Recycle selected files along with their paired .asd sidecar files.";
    cmd.label = "Ableton: Delete with .asd";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonCleanOrphanAsd";
    cmd.method = "OnCmdCleanOrphanAsd";
    cmd.desc = "Find and delete orphaned .asd files in the active folder whose parent audio file no longer exists.";
    cmd.label = "Ableton: Clean Orphan .asd";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonRenameWithKeyBpm";
    cmd.method = "OnCmdRenameWithKeyBpm";
    cmd.desc = "Append detected [BPM Key] tags from SQLite cache/analysis to selected audio files and sync .asd sidecars.";
    cmd.label = "Ableton: Smart-Rename with BPM & Key";
    cmd.template = "CAMELOT/S,DRYRUN/S";

    cmd = addCmdData.AddCommand();
    cmd.name = "AbletonWriteTags";
    cmd.method = "OnCmdWriteTags";
    cmd.desc = "Losslessly write detected BPM & Key tags into metadata for selected audio files.";
    cmd.label = "Ableton: Write BPM/Key Metadata";
}

// ---------------------------------------------------------------------------
// Global caches (per-session in-memory TTL cache to avoid repeated CLI calls)
// ---------------------------------------------------------------------------
var g_folderCache = {};       // dirLower -> { ts: ms, items: { fileLower: obj } }
var g_analyzeStarted = {};    // dirLower -> ts ms
var g_fso = new ActiveXObject("Scripting.FileSystemObject");
var g_shell = new ActiveXObject("WScript.Shell");

var CACHE_TTL_MS = 3000;
var ANALYZE_COOLDOWN_MS = 20000;

function GetCliPath() {
    var resolved = String(DOpus.FSUtil.Resolve("/dopusdata\\Script AddIns\\bin\\ableton_cli.exe"));
    if (g_fso.FileExists(resolved)) {
        return resolved;
    }
    var appData = g_shell.ExpandEnvironmentStrings("%APPDATA%");
    var fallback = appData + "\\GPSoftware\\Directory Opus\\Script AddIns\\bin\\ableton_cli.exe";
    if (g_fso.FileExists(fallback)) {
        return fallback;
    }
    return "";
}

function IsAudioExt(extLower) {
    return extLower === ".wav" || extLower === ".wave" || extLower === ".flac" ||
           extLower === ".aiff" || extLower === ".aif" || extLower === ".aifc" ||
           extLower === ".mp3";
}

function IsAlsExt(extLower) {
    return extLower === ".als";
}

function ReadUtf8File(filePath) {
    var stream = new ActiveXObject("ADODB.Stream");
    stream.Type = 2; // adTypeText
    stream.Charset = "utf-8";
    stream.Open();
    stream.LoadFromFile(filePath);
    var text = stream.ReadText(-1);
    stream.Close();
    return text;
}

// Minimal, safe recursive-descent JSON parser (works on ES3/ES5 JScript with zero eval).
function ParseJson(src) {
    var idx = 0;
    var len = src.length;

    function skipWs() {
        while (idx < len) {
            var ch = src.charCodeAt(idx);
            if (ch === 32 || ch === 9 || ch === 10 || ch === 13) {
                idx++;
            } else {
                break;
            }
        }
    }

    function parseString() {
        if (src.charAt(idx) !== "\"") {
            throw new Error("Expected '\"'");
        }
        idx++;
        var out = "";
        while (idx < len) {
            var ch = src.charAt(idx++);
            if (ch === "\"") {
                return out;
            }
            if (ch === "\\") {
                var esc = src.charAt(idx++);
                if (esc === "\"" || esc === "\\" || esc === "/") out += esc;
                else if (esc === "b") out += "\b";
                else if (esc === "f") out += "\f";
                else if (esc === "n") out += "\n";
                else if (esc === "r") out += "\r";
                else if (esc === "t") out += "\t";
                else if (esc === "u") {
                    var hex = src.substr(idx, 4);
                    idx += 4;
                    out += String.fromCharCode(parseInt(hex, 16));
                }
            } else {
                out += ch;
            }
        }
        throw new Error("Unterminated string");
    }

    function parseNumber() {
        var start = idx;
        if (src.charAt(idx) === "-") idx++;
        while (idx < len && src.charCodeAt(idx) >= 48 && src.charCodeAt(idx) <= 57) idx++;
        if (src.charAt(idx) === ".") {
            idx++;
            while (idx < len && src.charCodeAt(idx) >= 48 && src.charCodeAt(idx) <= 57) idx++;
        }
        if (src.charAt(idx) === "e" || src.charAt(idx) === "E") {
            idx++;
            if (src.charAt(idx) === "+" || src.charAt(idx) === "-") idx++;
            while (idx < len && src.charCodeAt(idx) >= 48 && src.charCodeAt(idx) <= 57) idx++;
        }
        return parseFloat(src.substring(start, idx));
    }

    function parseArray() {
        idx++; // skip '['
        var arr = [];
        skipWs();
        if (src.charAt(idx) === "]") {
            idx++;
            return arr;
        }
        while (idx < len) {
            arr.push(parseValue());
            skipWs();
            var ch = src.charAt(idx++);
            if (ch === "]") return arr;
            if (ch !== ",") throw new Error("Expected ',' or ']'");
        }
        throw new Error("Unterminated array");
    }

    function parseObject() {
        idx++; // skip '{'
        var obj = {};
        skipWs();
        if (src.charAt(idx) === "}") {
            idx++;
            return obj;
        }
        while (idx < len) {
            skipWs();
            var key = parseString();
            skipWs();
            if (src.charAt(idx++) !== ":") throw new Error("Expected ':'");
            obj[key] = parseValue();
            skipWs();
            var ch = src.charAt(idx++);
            if (ch === "}") return obj;
            if (ch !== ",") throw new Error("Expected ',' or '}'");
        }
        throw new Error("Unterminated object");
    }

    function parseValue() {
        skipWs();
        var ch = src.charAt(idx);
        if (ch === "\"") return parseString();
        if (ch === "{") return parseObject();
        if (ch === "[") return parseArray();
        if (ch === "t" && src.substr(idx, 4) === "true") { idx += 4; return true; }
        if (ch === "f" && src.substr(idx, 5) === "false") { idx += 5; return false; }
        if (ch === "n" && src.substr(idx, 4) === "null") { idx += 4; return null; }
        return parseNumber();
    }

    skipWs();
    if (idx >= len) return null;
    return parseValue();
}

function RunCliJsonHidden(argsString) {
    var cliPath = GetCliPath();
    if (!cliPath) {
        return null;
    }

    var tempDir = g_shell.ExpandEnvironmentStrings("%TEMP%");
    var tmpFile = tempDir + "\\dopus_ableton_" + (new Date().getTime()) + "_" + Math.floor(Math.random() * 100000) + ".json";
    var cmdLine = "cmd.exe /d /s /c \"\"" + cliPath + "\" " + argsString + " > \"" + tmpFile + "\" 2>nul\"";

    try {
        g_shell.Run(cmdLine, 0, true);
        if (g_fso.FileExists(tmpFile)) {
            var raw = ReadUtf8File(tmpFile);
            try { g_fso.DeleteFile(tmpFile, true); } catch (e1) {}
            if (raw && raw.length > 0) {
                return ParseJson(raw);
            }
        }
    } catch (e) {
        try {
            if (g_fso.FileExists(tmpFile)) g_fso.DeleteFile(tmpFile, true);
        } catch (e2) {}
    }
    return null;
}

function LaunchBackgroundAnalyze(dirPath) {
    if (!Script.config.AutoAnalyzeOnBrowse) {
        return;
    }
    var cliPath = GetCliPath();
    if (!cliPath) {
        return;
    }
    var key = dirPath.toLowerCase();
    var now = new Date().getTime();
    if (g_analyzeStarted[key] && (now - g_analyzeStarted[key]) < ANALYZE_COOLDOWN_MS) {
        return;
    }
    g_analyzeStarted[key] = now;

    var tagFlag = Script.config.AutoSaveBpmKeyMetadata ? " --write-tags" : "";
    var cmdLine = "cmd.exe /d /s /c \"\"" + cliPath + "\" analyze-dir \"" + dirPath + "\"" + tagFlag + " >nul 2>nul\"";
    try {
        g_shell.Run(cmdLine, 0, false);
    } catch (e) {}
}

function QueryFolderCached(dirPath) {
    var key = dirPath.toLowerCase();
    var now = new Date().getTime();
    var entry = g_folderCache[key];
    if (entry && (now - entry.ts) < CACHE_TTL_MS) {
        return entry.items;
    }

    var map = {};
    var resp = RunCliJsonHidden("query-dir \"" + dirPath + "\"");
    if (resp && resp.items) {
        for (var i = 0; i < resp.items.length; i++) {
            var it = resp.items[i];
            if (it && it.name) {
                map[it.name.toLowerCase()] = it;
            }
        }
        if (resp.cache_misses && resp.cache_misses > 0) {
            LaunchBackgroundAnalyze(dirPath);
        }
    }

    g_folderCache[key] = { ts: now, items: map };
    return map;
}

function OnAbletonColumn(scriptColData) {
    var item = scriptColData.item;
    if (!item || item.is_dir) {
        return;
    }

    var ext = String(item.ext).toLowerCase();
    var isAudio = IsAudioExt(ext);
    var isAls = IsAlsExt(ext);
    if (!isAudio && !isAls) {
        return;
    }

    var dirPath = String(item.path);
    var folderMap = QueryFolderCached(dirPath);
    var rec = folderMap[String(item.name).toLowerCase()];

    if (!rec) {
        if (isAudio) {
            var hasAsdFallback = g_fso.FileExists(String(item.realpath) + ".asd");
            scriptColData.columns("AbletonAsd").value = hasAsdFallback ? "OK" : "—";
        }
        return;
    }

    if (isAudio) {
        scriptColData.columns("AbletonAsd").value = rec.asd ? "OK" : "—";
        if (!rec.cached) {
            scriptColData.columns("AbletonBPM").value = "";
            scriptColData.columns("AbletonKey").value = "…";
            return;
        }

        if (rec.bpm && rec.bpm > 0) {
            scriptColData.columns("AbletonBPM").value = rec.bpm.toFixed(1);
            scriptColData.columns("AbletonBPM").sort = rec.bpm;
        }

        if (rec.key) {
            var keyText = rec.key;
            if (rec.camelot) {
                keyText += " / " + rec.camelot;
            }
            scriptColData.columns("AbletonKey").value = keyText;
        }

        if (typeof rec.lufs === "number") {
            scriptColData.columns("AbletonLUFS").value = rec.lufs.toFixed(1);
            scriptColData.columns("AbletonLUFS").sort = rec.lufs;
        }

        if (typeof rec.peak_dbfs === "number") {
            scriptColData.columns("AbletonPeak").value = (rec.peak_dbfs >= 0 ? "+" : "") + rec.peak_dbfs.toFixed(1);
            scriptColData.columns("AbletonPeak").sort = rec.peak_dbfs;
        }

        if (rec.sample_rate && rec.sample_rate > 0) {
            var khz = (rec.sample_rate / 1000).toFixed(rec.sample_rate % 1000 === 0 ? 0 : 1);
            var fmtStr = khz + "kHz";
            if (rec.bit_depth && rec.bit_depth > 0) {
                fmtStr += " / " + rec.bit_depth + "-bit";
            }
            scriptColData.columns("AbletonFormat").value = fmtStr;
        }
    } else if (isAls) {
        if (!rec.cached) {
            scriptColData.columns("AbletonAlsInfo").value = "…";
            return;
        }
        scriptColData.columns("AbletonAlsInfo").value = rec.summary || "";
        if (rec.bpm && rec.bpm > 0) {
            scriptColData.columns("AbletonBPM").value = rec.bpm.toFixed(1);
            scriptColData.columns("AbletonBPM").sort = rec.bpm;
        }
        if (rec.key) {
            scriptColData.columns("AbletonKey").value = rec.key;
        }
    }
}

// ---------------------------------------------------------------------------
// Automatic .asd sidecar sync when renaming audio files inside DOpus 13
// ---------------------------------------------------------------------------
function OnFileOperationComplete(data) {
    if (!Script.config.AutoRenameAsd || !data) {
        return;
    }

    try {
        if (String(data.action).toLowerCase() !== "rename") {
            return;
        }

        var mapObj = data.data;
        if (!mapObj || !mapObj.count) {
            return;
        }

        var e = new Enumerator(mapObj);
        for (; !e.atEnd(); e.moveNext()) {
            var oldPath = String(e.item());
            var newPath = String(mapObj(oldPath));
            var oldAsd = oldPath + ".asd";
            var newAsd = newPath + ".asd";

            if (g_fso.FileExists(oldAsd) && !g_fso.FileExists(newAsd)) {
                g_fso.MoveFile(oldAsd, newAsd);
                DOpus.Output("AbletonSuite: Synced .asd sidecar -> " + newAsd);
            }
        }
    } catch (err) {
        DOpus.Output("AbletonSuite: .asd rename sync skipped: " + err.message);
    }
}

// ---------------------------------------------------------------------------
// Custom Commands
// ---------------------------------------------------------------------------
function OnCmdSlice(scriptCmdData) {
    var func = scriptCmdData.func;
    var tab = func.sourcetab;
    if (!tab || tab.selected_files.count === 0) {
        DOpus.Output("AbletonSlice: No audio files selected.");
        return;
    }

    var cliPath = GetCliPath();
    if (!cliPath) {
        var warnDlg = func.Dlg();
        warnDlg.title = "Ableton Suite";
        warnDlg.message = "ableton_cli.exe was not found in Script AddIns\\bin.\nRun scripts\\deploy_plugin.ps1 to install it.";
        warnDlg.buttons = "OK";
        warnDlg.icon = "error";
        warnDlg.Show();
        return;
    }

    var threshold = String(Script.config.DefaultSliceThresholdDb || "-48");
    var minSilence = String(Script.config.DefaultSliceMinSilenceMs || "150");
    var minSlice = "80";
    var padMs = "5";

    if (func.args.got_arg.THRESHOLD) threshold = String(func.args.THRESHOLD);
    if (func.args.got_arg.MINSILENCE) minSilence = String(func.args.MINSILENCE);
    if (func.args.got_arg.MINSLICE) minSlice = String(func.args.MINSLICE);
    if (func.args.got_arg.PAD) padMs = String(func.args.PAD);

    if (!func.args.got_arg.NOUI) {
        var dlg = func.Dlg();
        dlg.title = "Ableton: Batch Silence Slicer";
        dlg.message = "Enter silence threshold (dBFS) and minimum gap (ms), separated by a comma:";
        dlg.default_text = threshold + ", " + minSilence;
        dlg.max = 64;
        dlg.buttons = "Slice|Cancel";
        if (dlg.Show() !== 1) {
            return;
        }
        var parts = String(dlg.input).split(",");
        if (parts.length >= 1) threshold = parts[0].replace(/^\s+|\s+$/g, "");
        if (parts.length >= 2) minSilence = parts[1].replace(/^\s+|\s+$/g, "");
    }

    var totalSlices = 0;
    var processedFiles = 0;
    var e = new Enumerator(tab.selected_files);
    for (; !e.atEnd(); e.moveNext()) {
        var f = e.item();
        if (!IsAudioExt(String(f.ext).toLowerCase())) {
            continue;
        }
        var resp = RunCliJsonHidden(
            "slice \"" + String(f.realpath) + "\" --threshold " + threshold +
            " --min-silence " + minSilence + " --min-slice " + minSlice + " --pad " + padMs);
        if (resp && resp.ok && resp.count) {
            totalSlices += resp.count;
            processedFiles++;
        } else if (resp && resp.error) {
            DOpus.Output("AbletonSlice error (" + f.name + "): " + resp.error);
        }
    }

    var cmd = func.command;
    cmd.RunCommand("Go REFRESH=source");

    var doneDlg = func.Dlg();
    doneDlg.title = "Ableton: Batch Silence Slicer";
    doneDlg.message = "Exported " + totalSlices + " slice(s) from " + processedFiles + " file(s).";
    doneDlg.buttons = "OK";
    doneDlg.icon = "info";
    doneDlg.Show();
}

function OnCmdAnalyzeFolder(scriptCmdData) {
    var tab = scriptCmdData.func.sourcetab;
    if (!tab) return;
    var dirPath = String(tab.path);
    var tagFlag = Script.config.AutoSaveBpmKeyMetadata ? " --write-tags" : "";
    var res = RunCliJsonHidden("analyze-dir \"" + dirPath + "\"" + tagFlag);
    delete g_folderCache[dirPath.toLowerCase()];

    scriptCmdData.func.command.RunCommand("Go REFRESH=source");
    if (res && res.ok) {
        var extra = (res.tagged && res.tagged > 0) ? (", tagged " + res.tagged) : "";
        DOpus.Output("AbletonSuite: Analyzed " + res.analyzed + " file(s), skipped " + res.skipped + " cached, failed " + res.failed + extra + ".");
    }
}

function RunPairedFileOp(scriptCmdData, opusVerb) {
    var func = scriptCmdData.func;
    var tab = func.sourcetab;
    if (!tab || tab.selected_files.count === 0) return;

    var cmd = DOpus.Create.Command();
    cmd.SetSourceTab(tab);
    if (func.desttab) {
        cmd.SetDestTab(func.desttab);
    }

    var e = new Enumerator(tab.selected_files);
    for (; !e.atEnd(); e.moveNext()) {
        var f = e.item();
        var full = String(f.realpath);
        cmd.AddFile(full);
        var asd = full + ".asd";
        if (g_fso.FileExists(asd)) {
            cmd.AddFile(asd);
        }
    }

    cmd.AddLine(opusVerb);
    cmd.Run();
}

function OnCmdCopyWithAsd(scriptCmdData) {
    RunPairedFileOp(scriptCmdData, "Copy");
}

function OnCmdMoveWithAsd(scriptCmdData) {
    RunPairedFileOp(scriptCmdData, "Copy MOVE");
}

function OnCmdDeleteWithAsd(scriptCmdData) {
    RunPairedFileOp(scriptCmdData, "Delete");
}

function OnCmdCleanOrphanAsd(scriptCmdData) {
    var func = scriptCmdData.func;
    var tab = func.sourcetab;
    if (!tab) return;

    var dirPath = String(tab.path);
    var folder = g_fso.GetFolder(dirPath);
    var orphans = [];

    var e = new Enumerator(folder.Files);
    for (; !e.atEnd(); e.moveNext()) {
        var file = e.item();
        var name = String(file.Name);
        if (name.length > 4 && name.slice(-4).toLowerCase() === ".asd") {
            var parentPath = String(file.Path).slice(0, -4);
            if (!g_fso.FileExists(parentPath)) {
                orphans.push(String(file.Path));
            }
        }
    }

    if (orphans.length === 0) {
        var okDlg = func.Dlg();
        okDlg.title = "Ableton: Clean Orphan .asd";
        okDlg.message = "No orphaned .asd sidecar files found in this folder.";
        okDlg.buttons = "OK";
        okDlg.icon = "info";
        okDlg.Show();
        return;
    }

    var confirmDlg = func.Dlg();
    confirmDlg.title = "Ableton: Clean Orphan .asd";
    confirmDlg.message = "Found " + orphans.length + " orphaned .asd file(s). Recycle them now?";
    confirmDlg.buttons = "Recycle|Cancel";
    confirmDlg.icon = "question";
    if (confirmDlg.Show() !== 1) return;

    var cmd = DOpus.Create.Command();
    cmd.SetSourceTab(tab);
    for (var i = 0; i < orphans.length; i++) {
        cmd.AddFile(orphans[i]);
    }
    cmd.AddLine("Delete");
    cmd.Run();
}

function SanitizeKeyTag(raw) {
    return String(raw || "").replace(/[<>:"\/\\|?*]/g, "").replace(/^\s+|\s+$/g, "");
}

function StripExistingAbletonTag(stem) {
    return String(stem).replace(/\s*\[[0-9]{2,3}(?:\.[0-9])?bpm[^\]]*\]\s*$/i, "");
}

function OnCmdRenameWithKeyBpm(scriptCmdData) {
    var func = scriptCmdData.func;
    var tab = func.sourcetab;
    if (!tab || tab.selected_files.count === 0) {
        DOpus.Output("AbletonRenameWithKeyBpm: No audio files selected.");
        return;
    }

    var cliPath = GetCliPath();
    if (!cliPath) {
        var warnDlg = func.Dlg();
        warnDlg.title = "Ableton: Smart-Rename";
        warnDlg.message = "ableton_cli.exe was not found in Script AddIns\\bin.\nRun scripts\\deploy_plugin.ps1 to install it.";
        warnDlg.buttons = "OK";
        warnDlg.icon = "error";
        warnDlg.Show();
        return;
    }

    var includeCamelot = Boolean(Script.config.RenameIncludeCamelot) || Boolean(func.args.got_arg.CAMELOT);
    var dryRun = Boolean(func.args.got_arg.DRYRUN);
    var dirPath = String(tab.path);
    var folderMap = QueryFolderCached(dirPath);

    var renamedCount = 0;
    var skippedCount = 0;
    var e = new Enumerator(tab.selected_files);
    for (; !e.atEnd(); e.moveNext()) {
        var f = e.item();
        var ext = String(f.ext);
        if (!IsAudioExt(ext.toLowerCase())) {
            continue;
        }

        var oldFull = String(f.realpath);
        var oldName = String(f.name);
        var rec = folderMap[oldName.toLowerCase()];
        if (!rec || !rec.cached) {
            rec = RunCliJsonHidden("analyze-file \"" + oldFull + "\"");
        }
        if (!rec) {
            skippedCount++;
            continue;
        }

        var tagParts = [];
        if (rec.bpm && rec.bpm > 0) {
            tagParts.push(Math.round(rec.bpm) + "bpm");
        }
        var keyStr = SanitizeKeyTag(rec.key);
        if (keyStr.length > 0) {
            tagParts.push(keyStr);
        }
        if (includeCamelot) {
            var camStr = SanitizeKeyTag(rec.camelot);
            if (camStr.length > 0) {
                tagParts.push(camStr);
            }
        }
        if (tagParts.length === 0) {
            skippedCount++;
            continue;
        }

        var stem = String(f.name_stem);
        var cleanStem = StripExistingAbletonTag(stem);
        var newName = cleanStem + " [" + tagParts.join(" ") + "]" + ext;
        if (newName === oldName) {
            skippedCount++;
            continue;
        }

        var parentDir = String(f.path);
        if (parentDir.charAt(parentDir.length - 1) !== "\\") {
            parentDir += "\\";
        }
        var newFull = parentDir + newName;
        if (g_fso.FileExists(newFull)) {
            DOpus.Output("AbletonRenameWithKeyBpm: Skipped (target exists) -> " + newName);
            skippedCount++;
            continue;
        }

        if (dryRun) {
            DOpus.Output("AbletonRenameWithKeyBpm [DRYRUN]: " + oldName + " -> " + newName);
            renamedCount++;
            continue;
        }

        try {
            var renCmd = DOpus.Create.Command();
            renCmd.SetSourceTab(tab);
            renCmd.AddFile(oldFull);
            var safeNewName = newName.replace(/"/g, "");
            renCmd.AddLine("Rename TO=\"" + safeNewName + "\"");
            renCmd.Run();

            var oldAsd = oldFull + ".asd";
            var newAsd = newFull + ".asd";
            if (g_fso.FileExists(oldAsd) && !g_fso.FileExists(newAsd)) {
                g_fso.MoveFile(oldAsd, newAsd);
            }
            renamedCount++;
        } catch (err) {
            DOpus.Output("AbletonRenameWithKeyBpm error (" + oldName + "): " + err.message);
            skippedCount++;
        }
    }

    if (!dryRun) {
        delete g_folderCache[dirPath.toLowerCase()];
        func.command.RunCommand("Go REFRESH=source");
    }

    var doneDlg = func.Dlg();
    doneDlg.title = "Ableton: Smart-Rename with BPM & Key";
    doneDlg.message = (dryRun ? "[DRYRUN] Would rename " : "Renamed ") +
        renamedCount + " file(s) (" + skippedCount + " skipped).";
    doneDlg.buttons = "OK";
    doneDlg.icon = "info";
    doneDlg.Show();
}

function OnCmdWriteTags(scriptCmdData) {
    var func = scriptCmdData.func;
    var tab = func.sourcetab;
    if (!tab || tab.selected_files.count === 0) {
        DOpus.Output("AbletonWriteTags: No audio files selected.");
        return;
    }

    var cliPath = GetCliPath();
    if (!cliPath) {
        var warnDlg = func.Dlg();
        warnDlg.title = "Ableton: Write BPM/Key Metadata";
        warnDlg.message = "ableton_cli.exe was not found in Script AddIns\\bin.\nRun scripts\\deploy_plugin.ps1 to install it.";
        warnDlg.buttons = "OK";
        warnDlg.icon = "error";
        warnDlg.Show();
        return;
    }

    var written = 0;
    var upToDate = 0;
    var failed = 0;
    var e = new Enumerator(tab.selected_files);
    for (; !e.atEnd(); e.moveNext()) {
        var f = e.item();
        if (!IsAudioExt(String(f.ext).toLowerCase())) {
            continue;
        }
        var resp = RunCliJsonHidden("write-tags \"" + String(f.realpath) + "\"");
        if (resp && resp.ok) {
            if (resp.status === "written") {
                written++;
            } else {
                upToDate++;
            }
        } else {
            failed++;
            if (resp && resp.error) {
                DOpus.Output("AbletonWriteTags error (" + f.name + "): " + resp.error);
            }
        }
    }

    delete g_folderCache[String(tab.path).toLowerCase()];
    func.command.RunCommand("Go REFRESH=source");

    var doneDlg = func.Dlg();
    doneDlg.title = "Ableton: Write BPM/Key Metadata";
    doneDlg.message = "Updated " + written + " file(s) (" + upToDate + " already up-to-date, " + failed + " failed).";
    doneDlg.buttons = "OK";
    doneDlg.icon = "info";
    doneDlg.Show();
}


