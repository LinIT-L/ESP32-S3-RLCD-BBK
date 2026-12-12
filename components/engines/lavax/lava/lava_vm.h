#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lava {

// Optional host file backend for the GVM1 file syscalls. When installed on a
// Vm, fopen()/fread()/... operate on real files (e.g. an SD card) instead of
// the in-memory virtual filesystem used by the host tests. Paths are resolved
// against the VM's current directory before reaching the backend.
class FileBackend {
public:
    virtual ~FileBackend() = default;
    // Opens `path` with the LavaX fopen mode ("rb", "rb+", "w", "a", ...).
    // Returns an opaque handle > 0, or 0 on failure.
    virtual int32_t open(const std::string& path, const std::string& mode) = 0;
    virtual int32_t read(int32_t handle, uint8_t* out, size_t count) = 0;
    virtual int32_t write(int32_t handle, const uint8_t* in, size_t count) = 0;
    // whence: 0 = start, 1 = current, 2 = end. Returns the new position or -1.
    virtual int32_t seek(int32_t handle, int32_t offset, int32_t whence) = 0;
    virtual int32_t tell(int32_t handle) = 0;
    virtual bool eof(int32_t handle) = 0;
    virtual void close(int32_t handle) = 0;
    // Directory operations used by FindFile/GetFileNum/FileList/MakeDir/...
    struct DirEntry {
        std::string name; // basename, not a full path
        bool directory = false;
        uint32_t size = 0;
    };
    virtual bool listDir(const std::string& /*path*/,
                         std::vector<DirEntry>& /*out*/) { return false; }
    virtual bool statPath(const std::string& /*path*/, bool& /*directory*/,
                          uint32_t& /*size*/) { return false; }
    virtual bool makeDir(const std::string& /*path*/) { return false; }
    virtual bool removeFile(const std::string& /*path*/) { return false; }
};

enum class VmStatus {
    kRunning,
    kWaitingForKey,
    // The program called Exec() and the shell must run the named program.
    // Unlike the in-VM nested task, the caller snapshots this VM, unloads it
    // to free all RAM, and restores it when the child exits.
    kSuspended,
    kFinished,
    kError,
};

class Hal {
public:
    virtual ~Hal() = default;
    virtual void clearScreen() = 0;
    // LavaXVM clearscreen() clears the offscreen draw buffer; SetGraphMode
    // instead memsets the visible LCD buffer. This hook clears the visible
    // buffer without touching the offscreen one.
    virtual void clearVisible() {}
    virtual void textOut(int32_t x, int32_t y, const char* text, int32_t mode) = 0;
    virtual void line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t mode) = 0;
    virtual void fillRect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode) = 0;
    virtual void rect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode) = 0;
    virtual void refresh() = 0;
    // Block transfer used by GVM1 getblock/writeblock. Coordinates are in the
    // LAVA viewport; rows are MSB-first packed, w/8 bytes per row (1bpp).
    virtual void getBlock(int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/,
                          int32_t /*mode*/, uint8_t* /*out*/) {}
    virtual void writeBlock(int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/,
                            int32_t /*mode*/, const uint8_t* /*in*/) {}
    // Monotonic milliseconds for the getms syscall.
    virtual uint32_t millis() const { return 0; }
    // Largest block the VM may allocate for a 24/32-bit program's data area.
    // 0 means "no information": the VM then uses a fixed host default.
    virtual size_t freeMemory() const { return 0; }
    // Total free heap, including blocks that are not individually large
    // enough for a contiguous data area. Automatic data paging uses this to
    // decide whether page frames can fit. 0 means "no information".
    virtual size_t totalFreeMemory() const { return 0; }
    // Pack the visible 160x80 viewport (20 bytes per row, MSB-first) into out.
    virtual void snapshotViewport(uint8_t* /*out*/) {}
    // Blocking delay used by the delay syscall.
    virtual void delayMs(int32_t /*ms*/) {}
    // Push the current visible buffer to the display without recompositing.
    virtual void flush() {}
    // True when a drawing pause makes it safe to present the composed frame.
    virtual bool needsPresent() const { return false; }
    // Screen shift/mirror used by the xdraw syscall.
    virtual void xdraw(int32_t /*mode*/) {}
    // Graph mode / palette updates (LavaXVM graph_mode, bgcolor, fgcolor,
    // palette[]). bgr points at 256 B,G,R triples.
    virtual void setGraphState(int32_t /*mode*/, int32_t /*bgcolor*/,
                               int32_t /*fgcolor*/) {}
    virtual void setPalette(const uint8_t* /*bgr*/) {}
    // LavaXVM c_fade(): blend the offscreen buffer into the visible one.
    virtual void fade(int32_t /*level*/) {}
    // LavaXVM Ellipsex(): centred at (x, y) with radii (rx, ry); any nonzero
    // fill draws the run-length filled shape, mode low bits 0 background /
    // 1 foreground / 2 invert. HAL buffer contract (all entry points): bit 64
    // set selects the visible buffer. The VM flips the reference's inverted
    // bit-64 for the point/line/circle/ellipse family before calling.
    virtual void ellipse(int32_t /*x*/, int32_t /*y*/, int32_t /*rx*/, int32_t /*ry*/,
                         int32_t /*fill*/, int32_t /*mode*/) {}
    // LavaXVM put_dot(): mode low bits 0 background / 1 foreground / 2 invert;
    // bit 64 set selects the visible buffer (the VM has already applied the
    // reference's bit-64 inversion for this family).
    virtual void point(int32_t /*x*/, int32_t /*y*/, int32_t /*mode*/) {}
    // LavaXVM getpoint: the raw visible-buffer byte (a palette index; 0/1 in
    // 2-colour mode).
    virtual int32_t getPoint(int32_t /*x*/, int32_t /*y*/) { return 0; }
    // LavaXVM update_lcd_small()/update_lcd_large(): draw one cell of the
    // text grid with its top-left corner at pixel (x, y). The VM applies the
    // reference small_left/small_up offsets; cell_w/cell_h are the cell size
    // in pixels; gb marks a double-byte glyph which spans two cells. code is
    // the raw ASCII byte for single-byte cells, or the raw GB2312 pair packed
    // as (lead << 8) | low for gb cells. Glyphs are drawn opaquely (0 bits
    // paint the background) on the visible screen, using the 6x12/12x12 fonts
    // for the small console and the 8x16/16x16 fonts for the large console.
    virtual void textLayerCell(int32_t /*x*/, int32_t /*y*/,
                               int32_t /*cell_w*/, int32_t /*cell_h*/,
                               bool /*gb*/, uint16_t /*code*/) {}
    // LavaXVM Adjust_Window(): resize the logical screen to the LAV window.
    // Returns false when the framebuffers cannot be allocated.
    virtual bool setScreenSize(int32_t /*width*/, int32_t /*height*/) { return true; }
    // True when framebuffers of exactly this size are already allocated and
    // can be reused instead of freed and reallocated.
    virtual bool hasScreenSize(int32_t /*width*/, int32_t /*height*/) const {
        return false;
    }
    // Headless tool programs (the on-device compiler) never draw. The HAL may
    // release its framebuffers and make drawing calls no-ops.
    virtual bool setHeadless(bool /*enabled*/) { return true; }
};

class Vm {
public:
    explicit Vm(Hal& hal) : hal_(hal) {}

    bool load(const uint8_t* data, size_t size);
    // Load by taking ownership of the program bytes. The caller's vector is
    // left empty, so the firmware does not need a second copy of a large .lav
    // while switching programs on the 320 KB heap.
    bool load(std::vector<uint8_t>&& program);
    // Load without copying: the image stays where it is (flash). The data
    // must outlive the VM; the VM never writes to the program image.
    bool loadView(const uint8_t* data, size_t size);
    // Stop the running program as if it had called Exit(code): close its
    // files and report kFinished so the shell can return to the launcher.
    // Ignored when the VM is already finished or in error.
    void requestExit(int32_t code = 0);
    int32_t exitCode() const { return exit_code_; }
    // Release the program image, virtual files, open file handles and all
    // execution state. Used before loading the next program from the card.
    void unload();
    // Diagnostics: allocated capacity of the program image (bytes).
    size_t codeCapacity() const { return code_.capacity(); }
    VmStatus step();
    bool injectKey(int32_t key);

    // Update the set of LAVA key codes that are physically held. Held keys
    // become pending for Getchar; a key stays pending until Getchar consumes
    // it, and a released key is forgotten. releasekey(0x80) re-arms keys that
    // are still held, matching GVM1 key-state semantics.
    void setHeldKeys(const std::vector<int32_t>& codes);

    // 0 = released/idle, 1 = pending (not yet read), 2 = consumed.
    uint8_t keyState(int32_t code) const;
    // Host diagnostics: observe every executed instruction (eip, opcode)
    // before it runs. Used by the host differential harness.
    using StepHook = std::function<void(uint32_t, uint8_t)>;
    void setStepHook(StepHook hook) { step_hook_ = std::move(hook); }
    // Host diagnostics: observe every data-memory store (eip, address, size,
    // value). Used by the host differential harness.
    using StoreHook = std::function<void(uint32_t, size_t, uint8_t, int32_t)>;
    void setStoreHook(StoreHook hook) { store_hook_ = std::move(hook); }
    // Host diagnostics: observe every fseek (id, offset, base, result).
    using SeekHook = std::function<void(int32_t, int32_t, int32_t, int32_t)>;
    void setSeekHook(SeekHook hook) { seek_hook_ = std::move(hook); }
    // Host diagnostics: observe every data-memory load (eip, address, size,
    // value). Used to trace the game's collision checks.
    using LoadHook = std::function<void(uint32_t, size_t, uint8_t, int32_t)>;
    void setLoadHook(LoadHook hook) { load_hook_ = std::move(hook); }
    // Load the small launcher data area (fixed size) rather than the
    // maxalloc-reserve profile used by games. Set it immediately before
    // load(); the caller clears it afterwards.
    void setMenuLoad(bool enabled) { menu_load_ = enabled; }
    // Headless tool profile: no screen buffers, small data reserve. Set it
    // immediately before load(); the caller clears it afterwards.
    void setHeadlessLoad(bool enabled) { headless_load_ = enabled; }
    // Embedded compiler profile: a fixed data area sized from lavac's own
    // stack requirement. The code image is borrowed from flash via loadView;
    // sizing data from "all free memory" would just give the freed code
    // image back to the data area. Set it immediately before load().
    void setLavacLoad(bool enabled) { lavac_load_ = enabled; }
    // Editor profile: free the screen buffers before sizing the data area,
    // keep the program's declared window, and let the caller allocate the
    // framebuffers again after load(). Set it immediately before load(); the
    // caller clears it afterwards.
    void setDeferredScreen(bool enabled) { deferred_screen_ = enabled; }
    // Editor profile: keep the screen buffers allocated (the launcher's
    // 320x240 window is reused) and give the program a fixed 33 KiB data
    // area instead of the maxalloc-reserve profile, whose 32 KiB reserve
    // leaves too little for the editor's globals.
    void setEditorLoad(bool enabled) { editor_load_ = enabled; }
    // Offline dictionary profile: its LXD indexes/articles stay on SD, so a
    // fixed 48 KiB data area is enough for the UI, current article and stack.
    void setDictionaryLoad(bool enabled) { dictionary_load_ = enabled; }
    // Shell-backed Exec(): the firmware sets this for the editor and the
    // on-device compiler. Exec() then suspends the VM (VmStatus::kSuspended)
    // instead of spawning an in-VM child, so the caller can checkpoint the
    // state to the card and reuse the RAM for the child program.
    void setHostExec(bool enabled) { host_exec_ = enabled; }
    const std::string& hostExecPath() const { return host_exec_path_; }
    const std::string& hostExecArgs() const { return host_exec_args_; }
    int32_t hostExecAttrib() const { return host_exec_attrib_; }
    // Resume after a host Exec(): push the child's exit code as Exec()'s
    // result and keep running at the instruction after the call.
    bool resumeHostExec(int32_t code);
    // LavaXVM CMDLINE for this task (the firmware passes launch arguments).
    void setCommandLine(const std::string& line) { command_line_ = line; }
    // Checkpoint the complete interpreter state. The data area and stack are
    // streamed through the callback, so saving a 112 KiB compiler snapshot
    // needs no second buffer. Restores data directly into the freshly
    // allocated area; leaves status_ at kRunning without pushing Exec's
    // result (the caller then calls resumeHostExec()).
    using StateWriter = std::function<bool(const uint8_t*, size_t)>;
    using StateReader = std::function<bool(uint8_t*, size_t)>;
    bool saveState(const StateWriter& write);
    bool restoreState(const StateReader& read);
    // checkkey(0x80) edge latch (diagnostics).
    uint8_t keyReported(int32_t code) const;

#ifdef LAVA_PROFILE
    // Device profiling build: per-opcode and 256-byte EIP-bucket counts.
    void resetProfile() {
        opcode_counts_.fill(0);
        eip_buckets_.fill(0);
        profile_steps_ = 0;
    }
    const std::array<uint32_t, 256>& opcodeCounts() const {
        return opcode_counts_;
    }
    const std::array<uint32_t, 1024>& eipBucketCounts() const {
        return eip_buckets_;
    }
    uint64_t profileSteps() const { return profile_steps_; }
#endif

    VmStatus status() const { return status_; }
    const std::string& error() const { return error_; }
    uint32_t eip() const { return static_cast<uint32_t>(eip_); }
    // Address width of the loaded program: 16, 24 or 32 (header byte 8).
    // "24" and "32" share the 24-bit encoding; 32 only changes the frame
    // argument offset emitted by lc's #bigram mode.
    uint8_t ramBits() const { return ram_bits_; }
    // Allocated VM data memory (diagnostics/tests).
    size_t dataSize() const { return data_.size(); }
    // Read-only view of VM data memory, for host diagnostics and tests.
    // Only valid for the non-paged (contiguous) mode.
    const uint8_t* dataMemory() const { return data_.data(); }
    // Request a logically contiguous data area of `bytes` backed by separate
    // page frames. Pass bytes=0 to return to the normal contiguous vector.
    // Call immediately before load(); the firmware clears it after load.
    void setPagedData(size_t bytes, size_t page_size = 4096) {
        paged_data_bytes_ = bytes;
        paged_data_page_size_ = page_size;
    }
    bool pagedData() const { return data_.paged(); }
    // True when the paged data mode was chosen automatically because the
    // requested data area did not fit in one contiguous block, rather than
    // by setPagedData()/PAGEDATA.
    bool autoPaged() const { return auto_paged_; }
    size_t dataPageSize() const { return data_.page_size_for_diag(); }
    size_t dataFrameCount() const { return data_.frame_count(); }
    // Debug/test write into VM data memory.
    void pokeData(size_t address, uint8_t value) {
        if (address < data_.size()) data_[address] = value;
    }
    // Debug/test read from VM data memory (works in paged mode too).
    uint8_t peekData(size_t address) const {
        return address < data_.size() ? data_[address] : 0;
    }
    // Current frame pointer (diagnostics).
    uint32_t framePointer() const { return ebp_; }
    // eip of the most recent TextOut syscall and its raw pointer argument.
    uint32_t lastTextEip() const { return last_text_eip_; }
    int32_t lastTextPointer() const { return last_text_pointer_; }
    // Return address of the frame that issued the last TextOut.
    uint32_t lastTextCaller() const { return last_text_caller_; }
    // Pointer pushed by the most recent STRING opcode (diagnostics).
    int32_t lastStringValue() const { return last_string_value_; }
    uint32_t lastStringEip() const { return last_string_eip_; }
    // Last FUNC opcode: argument count, frame base and copied stack slots.
    uint8_t lastFuncArgc() const { return last_func_argc_; }
    int32_t lastFuncFrame() const { return last_func_frame_; }
    const int32_t* lastFuncSlots() const { return last_func_slots_; }
    // Last STRLEN: raw pointer, resolved offset and result.
    int32_t lastStrlenPointer() const { return last_strlen_pointer_; }
    int32_t lastStrlenResult() const { return last_strlen_result_; }
    // Last checkkey call: argument and returned value (diagnostics).
    int32_t lastCheckkeyArg() const { return last_checkkey_arg_; }
    int32_t lastCheckkeyResult() const { return last_checkkey_result_; }

    // Virtual filesystem used by the GVM1 file syscalls. Read-only files can
    // point at flash; writable files keep their bytes in RAM.
    void addReadOnlyFile(const std::string& name, const uint8_t* data, size_t size);
    void addFile(const std::string& name, std::vector<uint8_t> data);
    // Install the real-file backend used by the file syscalls. Pass nullptr
    // to fall back to the in-memory virtual filesystem.
    void setFileBackend(FileBackend* backend) { file_backend_ = backend; }
    // LavaXVM lavReset() starts a program in the file manager's current
    // directory. The shell points this at the program's own directory so a
    // game can open data files that sit next to its .lav.
    void setWorkingDirectory(const std::string& path);
    const std::string& currentDirectory() const { return current_directory_; }
    // Copy a virtual file's current bytes (diagnostics/tests).
    bool readVirtualFile(const std::string& name, std::vector<uint8_t>& out) const;

private:
    // LavaXVM's 16-bit lRam window is 64 KiB; FlmDecode writes a block that can
    // run past 64 KiB (src + 8191), so keep a little headroom.
    static constexpr size_t kDataSize = 73728;
    static constexpr size_t kStackSize = 1024;
    static constexpr size_t kEntryPoint = 0x10;
    // 16-bit programs keep the established layout: the string arena and TBUF
    // sit in the top of the 64 KiB window (see LavaXVM alignment notes).
    static constexpr size_t kStringBuffer = 60000;
    static constexpr size_t kStringBufferEnd = 64000;
    static constexpr size_t kTextBuffer = 64000; // GVM1 TBUF console
    // 24/32-bit programs use the reference's low system area (lavaVM
    // set_sys_ram: TextBuffer 0x1400, string stack 0x1c00..0x2000) so the
    // whole 0x2000.. allocation above it is free for program data.
    static constexpr size_t kTextBufferWide = 0x1400;
    static constexpr size_t kStringBufferWide = 0x1c00;
    static constexpr size_t kStringBufferEndWide = 0x2000;
    // Data area sizing for 24/32-bit programs when the host reports memory.
    static constexpr size_t kDataReserve = 32768;      // leave room for the shell
    static constexpr size_t kMinDataSizeWide = 32768;  // below this, reject
    static constexpr size_t kMaxDataSizeWide = 2u * 1024u * 1024u;
    static constexpr size_t kDefaultDataSizeWide = 262144; // host default
    // The launcher is a small wide program loaded between games. Giving it a
    // fixed small data area instead of maxalloc-reserve keeps repeated
    // 320x240 <-> game transitions from eventually failing on heap
    // fragmentation (the 153 KiB screen buffers fragment the remainder).
    static constexpr size_t kMenuDataSize = 24576;
    // The editor's paged document store keeps 16 lines in RAM. Its code
    // image is borrowed from flash (editor_lav_start), so the data area can
    // be larger: font presets and the undo journal need extra globals.
    static constexpr size_t kEditorDataSize = 36000;
    // The dictionary streams LXD indexes/articles from SD and keeps only the
    // current 16 KiB article plus UI/candidate buffers and stack in VM data.
    static constexpr size_t kDictionaryDataSize = 49152;
    // lavac_device.lav's SETSP is 88,373. The previous headless profile
    // happened to give it 112,628 bytes (about 24 KiB of stack), which is
    // the configuration validated on the device. Keep that area fixed now
    // that the 110 KB code image lives in flash instead of the heap.
    static constexpr size_t kLavacDataSize = 112628;
    // Headless tools skip the framebuffers; keep only a small shell reserve so
    // the compiler gets most of the largest free block as its data area.
    static constexpr size_t kHeadlessReserve = 8192;

    bool wide() const { return ram_bits_ > 16; }
    uint32_t addressMask() const { return wide() ? 0xffffffu : 0xffffu; }
    uint32_t frameTag() const { return wide() ? 0x80000000u : 0x800000u; }
    uint32_t tagMask() const { return wide() ? 0x7000000u : 0x70000u; }
    uint32_t byteTag() const { return wide() ? 0x1000000u : 0x10000u; }
    uint32_t wordTag() const { return wide() ? 0x2000000u : 0x20000u; }
    uint32_t longTag() const { return wide() ? 0x4000000u : 0x40000u; }
    size_t addressBytes() const { return wide() ? 3 : 2; }
    // Read one inline data address (2 bytes for 16-bit, 3 for 24/32-bit).
    bool readAddressOperand(size_t offset, uint32_t& value) const;

    bool fail(const std::string& message);
    // Common lavReset()-style state reset used by both load() overloads.
    void resetForLoad();
    // Parse the image already installed in code_ and finish lavReset().
    bool loadImage();
    // LavaXVM div0_err(): stop the task with exit code -1.
    bool badExit(const std::string& message);
    // Close every open file (backend and VFS) and clear the handle table.
    void closeAllFiles();
    bool requireBytes(size_t count);
    bool takePendingKey(int32_t& key);
    bool readU24(size_t offset, uint32_t& value) const;
    bool push(int32_t value);
    bool pop(int32_t& value);
    bool readTarget(uint32_t& target);
    bool resolvePointer(int32_t pointer, size_t& offset);
    bool stringLength(size_t offset, size_t& length);
    // LavaXVM Exec(): nested task support. Creates a child VM that runs the
    // named .lav until Exit(); the exit code becomes the Exec result.
    VmStatus stepExecChild();
    void absorbFileSystem(Vm& child);
    // LavaXVM System(15): FLM delta/RLE video frame decoder working on lRam.
    bool flmDecode(int32_t source, int32_t object);
    // LavaXVM System(20): pinyin -> GB2312 code conversion.
    bool py2gb(int32_t position, int32_t source, int32_t object, uint32_t& result);
    // Format the data-memory string at `format` using the stack slots
    // [arg_begin, arg_end) as %c/%d/%s/%f/%% arguments. `ops`, when given,
    // records the console write units LavaXVM c_printf produces (literal and
    // %s GB pairs, %c always single) so printf() can reproduce its layout.
    struct ConsoleOp {
        uint8_t b0;
        uint8_t b1;
        bool pair;
        bool high;
    };
    bool formatArguments(size_t format, size_t arg_begin, size_t arg_end,
                         std::string& out, std::vector<ConsoleOp>* ops);
    // GVM1 text layer: append text to TBUF (handles \n and GB2312 pairs) and
    // redraw the grid.
    void printStringToTextLayer(const std::string& text,
                                const std::vector<ConsoleOp>* ops);
    void redrawTextLayer(int32_t mask);
    // LavaXVM setscreen(): select the 20xN (mode 0) or 26xM (mode 1) console
    // grid for the current ScreenWidth/ScreenHeight and clear TBUF.
    void setConsoleType(int32_t mode);
    // LavaXVM cout()/scr_up(): console cursor model.
    void consolePut(uint8_t c);
    void consoleScrollUp();
    bool loadData(size_t address, uint8_t size, int32_t& value);
    bool storeData(size_t address, uint8_t size, int32_t value);
    bool resolveTaggedAddress(int32_t tagged, size_t& offset, uint8_t& size,
                              uint8_t default_size = 0);
    // Join a relative name with the LavaXVM current directory.
    std::string resolvePath(const std::string& name) const;
    // True when the path names an existing virtual directory: the root, an
    // explicit MakeDir entry, or a parent of any virtual file/directory.
    bool directoryExists(const std::string& path) const;
    // Immediate children of a virtual directory (LavaXVM FindFile/GetFileNum;
    // names longer than 14 characters are skipped like get_total_files()).
    std::vector<std::string> directoryEntries(const std::string& path) const;
    // Same listing without the 14-character display cutoff and with the
    // directory flag, for LavaXVM FindFileEx/GetFileNumEx.
    std::vector<std::pair<std::string, bool>> directoryEntriesEx(
        const std::string& path) const;
    // LavaXVM FileList (interactive selector).
    std::string fileListEntry(int32_t index) const;
    void drawFileList();
    void handleFileListKey(int32_t key);
    void finishFileList(int32_t result, bool write_name);
    bool dataString(size_t offset, std::string& out) const;
    int32_t fileIndex(const std::string& name) const;
    bool promoteWritable(size_t index);
    void syncGraphicsBuffer(bool to_graph);

    Hal& hal_;
    // Program image: either owned heap bytes (loaded from the card) or a
    // borrowed read-only view of flash (the embedded lavac). The opcode loop
    // keeps using code_[i]/code_.size() for both.
    class CodeImage {
    public:
        void own(std::vector<uint8_t>&& bytes) {
            std::vector<uint8_t>().swap(owned_);
            owned_ = std::move(bytes);
            view_ = owned_.data();
            size_ = owned_.size();
        }
        void borrow(const uint8_t* data, size_t size) {
            std::vector<uint8_t>().swap(owned_);
            view_ = data;
            size_ = size;
        }
        void clear() {
            std::vector<uint8_t>().swap(owned_);
            view_ = nullptr;
            size_ = 0;
        }
        const uint8_t* data() const { return view_; }
        size_t size() const { return size_; }
        size_t capacity() const { return owned_.capacity(); }
        uint8_t operator[](size_t i) const { return view_[i]; }
    private:
        std::vector<uint8_t> owned_;
        const uint8_t* view_ = nullptr;
        size_t size_ = 0;
    };
    CodeImage code_;
    // Data memory. Normal programs use one contiguous vector. Paged programs
    // get a logically contiguous address space backed by separate page-sized
    // heap frames; every page is resident (no swap/writeback) but the frames
    // need not be contiguous. This lets a program request a block larger than
    // caps_largest as long as the total free heap is large enough.
    class DataStore {
    public:
        DataStore() = default;
        ~DataStore() { release(); }
        DataStore(const DataStore&) = delete;
        DataStore& operator=(const DataStore&) = delete;

        size_t size() const { return size_; }
        bool empty() const { return size_ == 0; }
        bool paged() const { return paged_; }
        size_t page_size_for_diag() const { return page_size_; }
        size_t frame_count() const { return allocated_frames_; }

        void release() {
            for (uint8_t* frame : frames_) std::free(frame);
            std::vector<uint8_t*>().swap(frames_);
            if (zero_frame_ != nullptr) {
                std::free(zero_frame_);
                zero_frame_ = nullptr;
            }
            std::vector<uint8_t>().swap(bytes_);
            size_ = 0;
            page_size_ = 0;
            page_shift_ = 0;
            page_mask_ = 0;
            paged_ = false;
            failed_ = false;
            allocated_frames_ = 0;
            cache_page_ = std::numeric_limits<size_t>::max();
            cache_ = nullptr;
        }

        bool assign(size_t bytes, uint8_t value) {
            release();
            bytes_.assign(bytes, value);
            size_ = bytes;
            return true;
        }

        bool assignPaged(size_t bytes, size_t page_size) {
            release();
            if (page_size < 1024 || page_size > 16384 ||
                (page_size & (page_size - 1)) != 0 || bytes > (4u << 20)) {
                return false;
            }
            page_size_ = page_size;
            page_shift_ = 0;
            while ((static_cast<size_t>(1) << page_shift_) < page_size) {
                ++page_shift_;
            }
            page_mask_ = page_size - 1;
            const size_t pages = (bytes + page_size - 1) / page_size;
            zero_frame_ = static_cast<uint8_t*>(std::malloc(page_size));
            if (zero_frame_ == nullptr) {
                release();
                return false;
            }
            std::memset(zero_frame_, 0, page_size);
            frames_.assign(pages, nullptr);
            allocated_frames_ = 0;
            failed_ = false;
            size_ = bytes;
            paged_ = true;
            cache_page_ = std::numeric_limits<size_t>::max();
            cache_ = nullptr;
            return true;
        }

        bool failed() const { return failed_; }

        uint8_t& operator[](size_t i) {
            if (!paged_) return bytes_[i];
            const size_t page = i >> page_shift_;
            const size_t offset = i & page_mask_;
            if (page >= frames_.size()) return zero_frame_[offset];
            if (frames_[page] == nullptr) {
                if (failed_) {
                    return zero_frame_[offset];
                }
                uint8_t* frame = static_cast<uint8_t*>(std::malloc(page_size_));
                if (frame == nullptr) {
                    failed_ = true;
                    return zero_frame_[offset];
                }
                std::memset(frame, 0, page_size_);
                frames_[page] = frame;
                ++allocated_frames_;
            }
            if (page != cache_page_) {
                cache_page_ = page;
                cache_ = frames_[page];
            }
            return cache_[offset];
        }
        const uint8_t& operator[](size_t i) const {
            if (!paged_) return bytes_[i];
            const size_t page = i >> page_shift_;
            const size_t offset = i & page_mask_;
            if (page >= frames_.size() || frames_[page] == nullptr) {
                return zero_frame_[offset];
            }
            return frames_[page][offset];
        }

        uint8_t* data() { return paged_ ? nullptr : bytes_.data(); }
        const uint8_t* data() const {
            return paged_ ? nullptr : bytes_.data();
        }

        // Return a contiguous span for a VM address; paged mode yields at most
        // the rest of the current page.
        bool span(size_t address, size_t want, uint8_t*& pointer, size_t& avail) {
            if (address >= size_) return false;
            if (!paged_) {
                pointer = bytes_.data() + address;
                avail = std::min(want, size_ - address);
                return true;
            }
            const size_t page = address >> page_shift_;
            const size_t offset = address & page_mask_;
            if (frames_[page] == nullptr) {
                if (failed_) return false;
                uint8_t* frame = static_cast<uint8_t*>(std::malloc(page_size_));
                if (frame == nullptr) {
                    failed_ = true;
                    return false;
                }
                std::memset(frame, 0, page_size_);
                frames_[page] = frame;
                ++allocated_frames_;
            }
            pointer = frames_[page] + offset;
            avail = std::min(std::min(want, page_size_ - offset), size_ - address);
            return true;
        }

        bool copyOut(size_t address, void* destination, size_t count) {
            uint8_t* out = static_cast<uint8_t*>(destination);
            while (count != 0) {
                uint8_t* source = nullptr;
                size_t avail = 0;
                if (!span(address, count, source, avail)) return false;
                std::memcpy(out, source, avail);
                address += avail;
                out += avail;
                count -= avail;
            }
            return true;
        }

        bool copyIn(size_t address, const void* source, size_t count) {
            const uint8_t* in = static_cast<const uint8_t*>(source);
            while (count != 0) {
                uint8_t* destination = nullptr;
                size_t avail = 0;
                if (!span(address, count, destination, avail)) return false;
                std::memcpy(destination, in, avail);
                address += avail;
                in += avail;
                count -= avail;
            }
            return true;
        }

        bool fill(size_t address, uint8_t value, size_t count) {
            while (count != 0) {
                uint8_t* destination = nullptr;
                size_t avail = 0;
                if (!span(address, count, destination, avail)) return false;
                std::memset(destination, value, avail);
                address += avail;
                count -= avail;
            }
            return true;
        }

        bool move(size_t destination, size_t source, size_t count) {
            if (count == 0) return true;
            if (!paged_) {
                std::memmove(bytes_.data() + destination, bytes_.data() + source,
                             count);
                return true;
            }
            std::vector<uint8_t> scratch(page_size_);
            const bool overlap = destination > source &&
                                 destination < source + count;
            size_t done = 0;
            while (done < count) {
                const size_t chunk =
                    std::min(page_size_, count - done);
                const size_t offset = overlap ? count - done - chunk : done;
                if (!copyOut(source + offset, scratch.data(), chunk)) return false;
                if (!copyIn(destination + offset, scratch.data(), chunk)) return false;
                done += chunk;
            }
            return true;
        }

        int compare(size_t first, size_t second, size_t count) const {
            if (!paged_) {
                return std::memcmp(bytes_.data() + first, bytes_.data() + second,
                                   count);
            }
            for (size_t i = 0; i < count; ++i) {
                const uint8_t a = (*this)[first + i];
                const uint8_t b = (*this)[second + i];
                if (a != b) return a < b ? -1 : 1;
            }
            return 0;
        }

        size_t copyString(size_t address, char* destination, size_t capacity) const {
            if (capacity == 0) return 0;
            size_t n = 0;
            while (n + 1 < capacity && address + n < size_) {
                const char c = static_cast<char>((*this)[address + n]);
                destination[n] = c;
                ++n;
                if (c == 0) return n - 1;
            }
            destination[n] = 0;
            return n;
        }

        template <typename Put>
        bool writeTo(Put put) const {
            if (!paged_) return put(bytes_.data(), bytes_.size());
            size_t remaining = size_;
            for (uint8_t* frame : frames_) {
                const size_t amount = std::min(remaining, page_size_);
                if (amount != 0 && !put(frame != nullptr ? frame : zero_frame_, amount)) {
                    return false;
                }
                remaining -= amount;
            }
            return true;
        }

        template <typename Get>
        bool readFrom(Get get) {
            if (!paged_) return get(bytes_.data(), bytes_.size());
            size_t remaining = size_;
            for (uint8_t*& frame : frames_) {
                const size_t amount = std::min(remaining, page_size_);
                if (amount != 0) {
                    if (frame == nullptr) {
                        frame = static_cast<uint8_t*>(std::malloc(page_size_));
                        if (frame == nullptr) return false;
                        ++allocated_frames_;
                    }
                    if (!get(frame, amount)) return false;
                }
                remaining -= amount;
            }
            return true;
        }

    private:
        std::vector<uint8_t> bytes_;
        std::vector<uint8_t*> frames_;
        size_t size_ = 0;
        size_t page_size_ = 0;
        size_t page_shift_ = 0;
        size_t page_mask_ = 0;
        bool paged_ = false;
        size_t cache_page_ = std::numeric_limits<size_t>::max();
        uint8_t* cache_ = nullptr;
        uint8_t* zero_frame_ = nullptr;
        size_t allocated_frames_ = 0;
        bool failed_ = false;
    };
    // Data memory is sized per program: 16-bit programs keep the fixed
    // 72 KiB window; 24/32-bit programs get as much as the host reports
    // (bounded by kMaxDataSizeWide).
    DataStore data_;
    std::string data_text_;
    std::vector<uint8_t> data_block_;
    size_t paged_data_bytes_ = 0;
    size_t paged_data_page_size_ = 4096;
    bool auto_paged_ = false;
    uint8_t ram_bits_ = 16;
    size_t text_buffer_ = kTextBuffer;
    size_t string_buffer_ = kStringBuffer;
    size_t string_buffer_end_ = kStringBufferEnd;
    std::array<int32_t, kStackSize> stack_{};
    std::array<uint8_t, 128> key_state_{}; // 0 released, 1 pending, 2 consumed
    std::array<uint8_t, 128> key_reported_{}; // new-press latch (diagnostics)
    // LavaXVM keeps a single pending key event (lav_key with bit 0x80); a new
    // key-down overwrites an unread one.
    int32_t pending_key_ = 0;
    // LavaXVM key model: physical level from the host poll. ReleaseKey()
    // clears this level for the affected keys, so a key that is still held
    // is latched again as a fresh key-down on the next poll (LavaXVM clears
    // cur_keyb and the next GetKeyboardState() poll sees the transition).
    std::array<uint8_t, 128> key_physical_{};
    // LavaXVM virtual filesystem directories and current directory.
    std::vector<std::string> virtual_dirs_;
    std::string current_directory_ = "/";
    // LavaXVM Exec() state: the nested task (child VM), its task attribute
    // word, and the start delay (wait_key=3 holds until no key is held).
    std::unique_ptr<Vm> exec_child_;
    bool exec_child_started_ = false;
    bool menu_load_ = false;
#ifdef LAVA_PROFILE
    std::array<uint32_t, 256> opcode_counts_{};
    std::array<uint32_t, 1024> eip_buckets_{};
    uint64_t profile_steps_ = 0;
#endif
    bool headless_load_ = false;
    bool deferred_screen_ = false;
    bool editor_load_ = false;
    bool dictionary_load_ = false;
    bool lavac_load_ = false;
    // Shell-backed Exec() request, filled in by opcode 208 when host_exec_.
    bool host_exec_ = false;
    std::string host_exec_path_;
    std::string host_exec_args_;
    int32_t host_exec_attrib_ = 0;
    int32_t attrib_ = 0;
    int32_t task_level_ = 0;
    // LavaXVM CMDLINE (set by Exec for the child, empty at top level).
    std::string command_line_;
    int32_t exit_code_ = 0;
    // LavaXVM graph state: graph_mode 1 (2-colour), 4 (16-colour) or 8
    // (256-colour), bgcolor/fgcolor and the B,G,R palette triples.
    uint8_t bgcolor_ = 0;
    uint8_t fgcolor_ = 15;
    uint16_t graph_mode_ = 1;
    std::array<uint8_t, 768> palette_{};
    void resetPalette(); // LavaXVM SetPalette()
    void pushPalette() const { hal_.setPalette(palette_.data()); }
    void pushGraphState() const {
        hal_.setGraphState(graph_mode_, bgcolor_, fgcolor_);
    }
    // LavaXVM SetList state (used by GetFileNum/FindFile and the file list).
    int32_t list_first_file_ = 0;
    int32_t list_curr_file_ = 0;
    uint8_t list_set_ = 0;
    // Virtual clock (GetTime/SetTime): seconds since midnight plus uptime.
    uint32_t time_base_seconds_ = 0;
    uint32_t time_origin_ms_ = 0;
    uint16_t clock_year_ = 2026;
    uint8_t clock_month_ = 11;
    uint8_t clock_day_ = 27;
    uint8_t clock_weekday_ = 5; // 2026-11-27 is a Friday (0 = Sunday)
    // LavaXVM c_secret() inline secret byte.
    uint8_t secret_ = 0;
    // FileList interactive selector state (opcode 193).
    bool file_list_active_ = false;
    size_t file_list_address_ = 0;
    int32_t file_list_total_ = 0;
    struct VirtualFile {
        std::string name;
        std::vector<uint8_t> owned;
        const uint8_t* external = nullptr;
        size_t external_size = 0;
        bool writable = false;
        const uint8_t* bytes() const { return external ? external : owned.data(); }
        size_t size() const { return external ? external_size : owned.size(); }
    };
    struct FileHandle {
        bool open = false;
        bool backend = false;       // handle belongs to file_backend_
        int32_t backend_handle = 0;
        std::string backend_path;
        size_t file = 0;
        size_t position = 0;
        bool writable = false;
        bool readable = false;
    };
    std::vector<VirtualFile> virtual_files_;
    std::array<FileHandle, 8> file_handles_{};
    FileBackend* file_backend_ = nullptr;
    StepHook step_hook_;
    StoreHook store_hook_;
    SeekHook seek_hook_;
    LoadHook load_hook_;
    // LavaXVM pop_val() result, consumed by the conditional jumps.
    int32_t last_result_ = 0;
    size_t eip_ = kEntryPoint;
    size_t esp_ = 0;
    uint32_t ebp_ = 0;
    uint32_t ebp2_ = 0;
    size_t string_pointer_ = kStringBuffer;
    // Logical LavaX window (LAV header bytes 9/10, clamped 160..320 x
    // 80..240) and the console grid derived from it by setscreen().
    int32_t screen_width_ = 160;
    int32_t screen_height_ = 80;
    int32_t small_left_ = 2;
    int32_t small_up_ = 1;
    int32_t small_down_ = 2;
    // LavaX console cursor, matching LavaXVM's scr_x/scr_y/scr_off (cout).
    uint8_t scr_x_ = 0;
    uint8_t scr_y_ = 0;
    uint16_t scr_off_ = 0;
    uint8_t curr_cpr_ = 20;
    uint8_t curr_rps_ = 5;
    uint8_t screen_type_ = 0;  // 0 = large (8x16), 1 = small (6x13)
    VmStatus status_ = VmStatus::kFinished;
    uint32_t rnd_seed_ = 0;
    bool getchar_consumed_ = false;
    uint32_t last_text_eip_ = 0;
    int32_t last_text_pointer_ = 0;
    uint32_t last_text_caller_ = 0;
    int32_t last_string_value_ = 0;
    uint32_t last_string_eip_ = 0;
    uint8_t last_func_argc_ = 0;
    int32_t last_func_frame_ = 0;
    int32_t last_func_slots_[4] = {0, 0, 0, 0};
    int32_t last_strlen_pointer_ = 0;
    int32_t last_strlen_result_ = 0;
    int32_t last_checkkey_arg_ = 0;
    int32_t last_checkkey_result_ = 0;
    std::string error_;
};

} // namespace lava
