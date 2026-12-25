// Package webr provides zero-cgo (CGO_ENABLED=0) Go bindings for libwebr
// (include/webr/webr.h, C11 ABI v1.0) powered by github.com/ebitengine/purego.
//
// No C compiler is required to build or cross-compile Go applications using
// this package. At runtime, it loads libwebr.so (Linux), libwebr.dylib (macOS),
// or webr.dll (Windows) via LoadLibrary() or the WEBR_LIB_PATH environment variable.
package webr

import (
	"errors"
	"fmt"
	"os"
	"runtime"
	"strings"
	"sync"
	"unsafe"

	"github.com/ebitengine/purego"
)

// ABI & version constants matching include/webr/webr.h.
const (
	ABIVersion   uint32 = 0x00010000
	VersionMajor        = 0
	VersionMinor        = 1
	VersionPatch        = 0

	NodeIDNull uint64 = 0
	IndexNone  uint32 = 0xFFFFFFFF
)

// Status mirrors webr_status_t from include/webr/webr.h.
type Status int32

const (
	StatusOK                   Status = 0
	ErrInvalidArg              Status = 1
	ErrOOM                     Status = 2
	ErrResourceLimit           Status = 3
	ErrTimeout                 Status = 4
	ErrCancelled               Status = 5
	ErrNetwork                 Status = 6
	ErrSSRFBlocked             Status = 7
	ErrPolicyDenied            Status = 8
	ErrStaleNode               Status = 9
	ErrNotFound                Status = 10
	ErrAmbiguousTarget         Status = 11
	ErrNotVisible              Status = 12
	ErrDisabled                Status = 13
	ErrJSException             Status = 14
	StatusConfirmationRequired Status = 15
	StatusEscalationRequired   Status = 16
	ErrInternal                Status = 255
)

// TierPolicy mirrors webr_tier_policy_t.
type TierPolicy int32

const (
	TierAuto     TierPolicy = 0
	TierZeroOnly TierPolicy = 1
	TierForceJS  TierPolicy = 2
)

// EscalationReason mirrors webr_escalation_reason_t.
type EscalationReason int32

const (
	EscalationNone       EscalationReason = 0
	EscalationChallenge  EscalationReason = 1
	EscalationCanvasUI   EscalationReason = 2
	EscalationAuthPopup  EscalationReason = 3
	EscalationMissingAPI EscalationReason = 4
	EscalationJSCrash    EscalationReason = 5
)

// Role mirrors webr_role_t from include/webr/webr.h.
type Role uint8

const (
	RoleDocument           Role = 0
	RoleMain               Role = 1
	RoleNavigation         Role = 2
	RoleBanner             Role = 3
	RoleContentInfo        Role = 4
	RoleRegion             Role = 5
	RoleSearch             Role = 6
	RoleForm               Role = 7
	RoleDialog             Role = 8
	RoleAlert              Role = 9
	RoleHeading            Role = 10
	RoleParagraph          Role = 11
	RoleText               Role = 12
	RoleList               Role = 13
	RoleListItem           Role = 14
	RoleTable              Role = 15
	RoleRow                Role = 16
	RoleCell               Role = 17
	RoleColumnHeader       Role = 18
	RoleLink               Role = 19
	RoleButton             Role = 20
	RoleTextbox            Role = 21
	RoleSearchbox          Role = 22
	RolePassword           Role = 23
	RoleCheckbox           Role = 24
	RoleRadio              Role = 25
	RoleCombobox           Role = 26
	RoleOption             Role = 27
	RoleTab                Role = 28
	RoleTabPanel           Role = 29
	RoleMenu               Role = 30
	RoleMenuItem           Role = 31
	RoleImg                Role = 32
	RoleGenericInteractive Role = 33
)

// ErrClosed is returned when operating on an already closed Engine, Session, Page, or Snapshot.
var ErrClosed = errors.New("webr: handle is closed")

// Error represents a structured error returned by libwebr.
type Error struct {
	Code             Status
	EscalationReason EscalationReason
	HTTPStatus       int32
	Message          string
	DetailJSON       string
}

func (e *Error) Error() string {
	if e.Message != "" {
		return fmt.Sprintf("webr error (%d): %s", int32(e.Code), e.Message)
	}
	return fmt.Sprintf("webr error (%d)", int32(e.Code))
}

// EngineConfig configures a WebR Engine instance.
type EngineConfig struct {
	UserAgent          string
	CABundlePath       string
	ProxyURL           string
	BlockPrivateIPs    bool
	DefaultJSMemLimit  uint64
	DefaultDocMemLimit uint64
	DefaultTimeoutMs   uint32
}

// DefaultEngineConfig returns an EngineConfig initialized with safe WebR defaults.
func DefaultEngineConfig() EngineConfig {
	return EngineConfig{
		BlockPrivateIPs: true,
	}
}

// NavOpts configures Page.Navigate.
type NavOpts struct {
	TierPolicy      TierPolicy
	WaitUntil       string
	TimeoutMs       uint32
	LoadStylesheets bool
}

// DefaultNavOpts returns navigation options matching webr_nav_opts_init.
func DefaultNavOpts() NavOpts {
	return NavOpts{
		TierPolicy:      TierAuto,
		WaitUntil:       "domcontentloaded",
		LoadStylesheets: true,
	}
}

// SnapshotOpts configures Page.Snapshot and Page.SnapshotJSON.
type SnapshotOpts struct {
	Mode                  string
	SinceEpoch            uint64
	ScopeRef              string
	MaxNodes              uint32
	MaxTextChars          uint32
	IncludeForms          bool
	IncludeStructuredData bool
	IncludeTools          bool
}

// DefaultSnapshotOpts returns snapshot options matching webr_snapshot_opts_init.
func DefaultSnapshotOpts() SnapshotOpts {
	return SnapshotOpts{
		Mode:                  "full",
		IncludeForms:          true,
		IncludeStructuredData: true,
		IncludeTools:          true,
	}
}

// AgentNode is a Go-owned copy of a single Track A APIR node view.
type AgentNode struct {
	SourceNode   uint64
	RefID        uint32
	ParentIdx    uint32
	FirstChild   uint32
	NextSibling  uint32
	Role         Role
	HeadingLevel uint8
	Actions      uint16
	States       uint16
	Name         string
	Value        string
	Text         string
}

/* ==========================================================================
 * C11 ABI v1.0 Struct Layouts (exact match with include/webr/webr.h)
 * ========================================================================== */

type cWebrBuf struct {
	data *byte
	len  uintptr
}

type cWebrStrView struct {
	ptr *byte
	len uintptr
}

type cWebrErrorInfo struct {
	code             int32
	escalationReason int32
	httpStatus       int32
	message          *byte
	detailJSON       *byte
}

type cWebrEngineConfig struct {
	structSize         uint32
	abiVersion         uint32
	userAgent          *byte
	caBundlePath       *byte
	proxyURL           *byte
	blockPrivateIPs    bool
	defaultJSMemLimit  uintptr
	defaultDocMemLimit uintptr
	defaultTimeoutMs   uint32
	hostHooks          uintptr
}

type cWebrNavOpts struct {
	structSize      uint32
	tierPolicy      int32
	waitUntil       *byte
	timeoutMs       uint32
	loadStylesheets bool
}

type cWebrSnapshotOpts struct {
	structSize            uint32
	mode                  *byte
	sinceEpoch            uint64
	scopeRef              *byte
	maxNodes              uint32
	maxTextChars          uint32
	includeForms          bool
	includeStructuredData bool
	includeTools          bool
}

type cWebrAgentNodeView struct {
	sourceNode   uint64
	refID        uint32
	parentIdx    uint32
	firstChild   uint32
	nextSibling  uint32
	role         uint8
	headingLevel uint8
	actions      uint16
	states       uint16
	name         cWebrStrView
	value        cWebrStrView
	text         cWebrStrView
}

/* ==========================================================================
 * Dynamic Function Table (all 31 exported C11 ABI symbols via purego)
 * ========================================================================== */

type libAPI struct {
	loaded     bool
	loadedPath string
	handle     uintptr

	versionString      func() *byte
	engineConfigInit   func(*cWebrEngineConfig)
	navOptsInit        func(*cWebrNavOpts)
	snapshotOptsInit   func(*cWebrSnapshotOpts)
	engineCreate       func(*cWebrEngineConfig, *uintptr) int32
	engineDestroy      func(uintptr)
	sessionCreate      func(uintptr, *uintptr) int32
	sessionDestroy     func(uintptr)
	sessionCancel      func(uintptr)
	sessionExportState func(uintptr, bool, *cWebrBuf) int32
	sessionImportState func(uintptr, *byte, uintptr) int32
	sessionAddGrant    func(uintptr, *byte, uintptr) int32
	pageCreate         func(uintptr, *uintptr) int32
	pageDestroy        func(uintptr)
	pageNavigate       func(uintptr, *byte, *cWebrNavOpts) int32
	pageLoadHTML       func(uintptr, *byte, uintptr, *byte) int32
	pageSnapshot       func(uintptr, *cWebrSnapshotOpts, *uintptr) int32
	snapshotDomEpoch   func(uintptr) uint64
	snapshotNodeCount  func(uintptr) uintptr
	snapshotGetNode    func(uintptr, uintptr, *cWebrAgentNodeView) bool
	snapshotToJSON     func(uintptr, *cWebrBuf) int32
	snapshotDestroy    func(uintptr)
	pageSnapshotJSON   func(uintptr, *cWebrSnapshotOpts, *cWebrBuf) int32
	pageActJSON        func(uintptr, *byte, uintptr, *cWebrBuf) int32
	pageCallTool       func(uintptr, *byte, *byte, uintptr, bool, *cWebrBuf) int32
	pageEvalJS         func(uintptr, *byte, uintptr, *cWebrBuf) int32
	pageExportHandoff  func(uintptr, bool, *cWebrBuf) int32
	sessionGetEpollFD  func(uintptr) int32
	sessionPollOnce    func(uintptr, int32) int32
	sessionLastError   func(uintptr) *cWebrErrorInfo
	bufFree            func(*cWebrBuf)
}

var (
	libMu sync.Mutex
	api   libAPI
)

// LoadLibrary explicitly loads the libwebr shared library (libwebr.so /
// libwebr.dylib / webr.dll) from path. If path is empty, it checks
// WEBR_LIB_PATH and standard platform paths. Calling LoadLibrary after the
// library is already loaded returns the active library path.
func LoadLibrary(path string) (string, error) {
	libMu.Lock()
	defer libMu.Unlock()
	if api.loaded {
		return api.loadedPath, nil
	}
	if err := loadLocked(path); err != nil {
		return "", err
	}
	return api.loadedPath, nil
}

func ensureLoaded() error {
	libMu.Lock()
	defer libMu.Unlock()
	if api.loaded {
		return nil
	}
	return loadLocked("")
}

func loadLocked(explicitPath string) error {
	var candidates []string
	if strings.TrimSpace(explicitPath) != "" {
		candidates = []string{strings.TrimSpace(explicitPath)}
	} else if envPath := strings.TrimSpace(os.Getenv("WEBR_LIB_PATH")); envPath != "" {
		candidates = []string{envPath}
	} else {
		candidates = defaultLibCandidates()
	}

	var (
		handle  uintptr
		chosen  string
		lastErr error
	)
	for _, cand := range candidates {
		h, err := openLibrary(cand)
		if err == nil && h != 0 {
			handle = h
			chosen = cand
			break
		}
		lastErr = err
	}
	if handle == 0 {
		return fmt.Errorf(
			"webr: unable to load libwebr shared library (tried %s; set WEBR_LIB_PATH or call webr.LoadLibrary): %w",
			strings.Join(candidates, ", "), lastErr,
		)
	}

	var next libAPI
	next.handle = handle
	next.loadedPath = chosen

	purego.RegisterLibFunc(&next.versionString, handle, "webr_version_string")
	purego.RegisterLibFunc(&next.engineConfigInit, handle, "webr_engine_config_init")
	purego.RegisterLibFunc(&next.navOptsInit, handle, "webr_nav_opts_init")
	purego.RegisterLibFunc(&next.snapshotOptsInit, handle, "webr_snapshot_opts_init")
	purego.RegisterLibFunc(&next.engineCreate, handle, "webr_engine_create")
	purego.RegisterLibFunc(&next.engineDestroy, handle, "webr_engine_destroy")
	purego.RegisterLibFunc(&next.sessionCreate, handle, "webr_session_create")
	purego.RegisterLibFunc(&next.sessionDestroy, handle, "webr_session_destroy")
	purego.RegisterLibFunc(&next.sessionCancel, handle, "webr_session_cancel")
	purego.RegisterLibFunc(&next.sessionExportState, handle, "webr_session_export_state")
	purego.RegisterLibFunc(&next.sessionImportState, handle, "webr_session_import_state")
	purego.RegisterLibFunc(&next.sessionAddGrant, handle, "webr_session_add_identity_grant")
	purego.RegisterLibFunc(&next.pageCreate, handle, "webr_page_create")
	purego.RegisterLibFunc(&next.pageDestroy, handle, "webr_page_destroy")
	purego.RegisterLibFunc(&next.pageNavigate, handle, "webr_page_navigate")
	purego.RegisterLibFunc(&next.pageLoadHTML, handle, "webr_page_load_html")
	purego.RegisterLibFunc(&next.pageSnapshot, handle, "webr_page_snapshot")
	purego.RegisterLibFunc(&next.snapshotDomEpoch, handle, "webr_snapshot_dom_epoch")
	purego.RegisterLibFunc(&next.snapshotNodeCount, handle, "webr_snapshot_node_count")
	purego.RegisterLibFunc(&next.snapshotGetNode, handle, "webr_snapshot_get_node")
	purego.RegisterLibFunc(&next.snapshotToJSON, handle, "webr_snapshot_to_json")
	purego.RegisterLibFunc(&next.snapshotDestroy, handle, "webr_snapshot_destroy")
	purego.RegisterLibFunc(&next.pageSnapshotJSON, handle, "webr_page_snapshot_json")
	purego.RegisterLibFunc(&next.pageActJSON, handle, "webr_page_act_json")
	purego.RegisterLibFunc(&next.pageCallTool, handle, "webr_page_call_tool")
	purego.RegisterLibFunc(&next.pageEvalJS, handle, "webr_page_eval_js")
	purego.RegisterLibFunc(&next.pageExportHandoff, handle, "webr_page_export_handoff")
	purego.RegisterLibFunc(&next.sessionGetEpollFD, handle, "webr_session_get_epoll_fd")
	purego.RegisterLibFunc(&next.sessionPollOnce, handle, "webr_session_poll_once")
	purego.RegisterLibFunc(&next.sessionLastError, handle, "webr_session_last_error")
	purego.RegisterLibFunc(&next.bufFree, handle, "webr_buf_free")

	next.loaded = true
	api = next
	return nil
}

// Version returns the libwebr version string (or "" if the library could not be loaded).
func Version() string {
	if err := ensureLoaded(); err != nil {
		return ""
	}
	return cStrToGo(api.versionString())
}

// Engine wraps a webr_engine_t* handle.
type Engine struct {
	mu  sync.Mutex
	ptr uintptr
}

// NewEngine creates a new WebR Engine. Pass nil for default configuration.
func NewEngine(cfg *EngineConfig) (*Engine, error) {
	if err := ensureLoaded(); err != nil {
		return nil, err
	}

	var ccfg cWebrEngineConfig
	api.engineConfigInit(&ccfg)

	var keep [][]byte
	if cfg != nil {
		if cfg.UserAgent != "" {
			p, b := toCString(cfg.UserAgent)
			keep = append(keep, b)
			ccfg.userAgent = p
		}
		if cfg.CABundlePath != "" {
			p, b := toCString(cfg.CABundlePath)
			keep = append(keep, b)
			ccfg.caBundlePath = p
		}
		if cfg.ProxyURL != "" {
			p, b := toCString(cfg.ProxyURL)
			keep = append(keep, b)
			ccfg.proxyURL = p
		}
		ccfg.blockPrivateIPs = cfg.BlockPrivateIPs
		if cfg.DefaultJSMemLimit > 0 {
			ccfg.defaultJSMemLimit = uintptr(cfg.DefaultJSMemLimit)
		}
		if cfg.DefaultDocMemLimit > 0 {
			ccfg.defaultDocMemLimit = uintptr(cfg.DefaultDocMemLimit)
		}
		if cfg.DefaultTimeoutMs > 0 {
			ccfg.defaultTimeoutMs = cfg.DefaultTimeoutMs
		}
	}

	var out uintptr
	st := Status(api.engineCreate(&ccfg, &out))
	runtime.KeepAlive(keep)
	runtime.KeepAlive(&ccfg)

	if st != StatusOK {
		return nil, &Error{Code: st, Message: "webr_engine_create failed"}
	}
	return &Engine{ptr: out}, nil
}

// NewSession creates a new isolated Session belonging to this Engine.
func (e *Engine) NewSession() (*Session, error) {
	return NewSession(e)
}

// Close releases the underlying webr_engine_t handle. Safe to call multiple times.
func (e *Engine) Close() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.ptr != 0 {
		api.engineDestroy(e.ptr)
		e.ptr = 0
	}
	return nil
}

// Session wraps a webr_session_t* handle.
type Session struct {
	mu  sync.Mutex
	ptr uintptr
}

// NewSession creates a new WebR Session attached to the given Engine.
func NewSession(engine *Engine) (*Session, error) {
	if engine == nil {
		return nil, &Error{Code: ErrInvalidArg, Message: "engine is nil"}
	}
	engine.mu.Lock()
	defer engine.mu.Unlock()
	if engine.ptr == 0 {
		return nil, ErrClosed
	}
	var out uintptr
	st := Status(api.sessionCreate(engine.ptr, &out))
	if st != StatusOK {
		return nil, &Error{Code: st, Message: "webr_session_create failed"}
	}
	return &Session{ptr: out}, nil
}

// NewPage creates a new Page attached to this Session.
func (s *Session) NewPage() (*Page, error) {
	return NewPage(s)
}

// Cancel requests thread-safe cancellation of any in-flight operation in this Session.
func (s *Session) Cancel() {
	s.mu.Lock()
	ptr := s.ptr
	s.mu.Unlock()
	if ptr != 0 {
		api.sessionCancel(ptr)
	}
}

// ExportState serializes session cookies and localStorage as JSON.
func (s *Session) ExportState(includeSecrets bool) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return "", ErrClosed
	}
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.sessionExportState(s.ptr, includeSecrets, &buf))
	if st != StatusOK {
		return "", sessionErrorLocked(s.ptr, st, "webr_session_export_state failed")
	}
	return bufToString(&buf), nil
}

// ImportState imports serialized session state JSON into this Session.
func (s *Session) ImportState(stateJSON []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return ErrClosed
	}
	p, l := bytesPtrLen(stateJSON)
	st := Status(api.sessionImportState(s.ptr, p, l))
	runtime.KeepAlive(stateJSON)
	if st != StatusOK {
		return sessionErrorLocked(s.ptr, st, "webr_session_import_state failed")
	}
	return nil
}

// AddIdentityGrant registers an origin-scoped identity credential grant JSON.
func (s *Session) AddIdentityGrant(grantJSON []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return ErrClosed
	}
	p, l := bytesPtrLen(grantJSON)
	st := Status(api.sessionAddGrant(s.ptr, p, l))
	runtime.KeepAlive(grantJSON)
	if st != StatusOK {
		return sessionErrorLocked(s.ptr, st, "webr_session_add_identity_grant failed")
	}
	return nil
}

// EpollFD returns the underlying event-loop descriptor (epoll on Linux, kqueue
// on macOS, -1 on Windows).
func (s *Session) EpollFD() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return -1
	}
	return int(api.sessionGetEpollFD(s.ptr))
}

// PollOnce steps the session event loop once with the given timeout in milliseconds.
func (s *Session) PollOnce(timeoutMs int) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return ErrClosed
	}
	st := Status(api.sessionPollOnce(s.ptr, int32(timeoutMs)))
	if st != StatusOK {
		return sessionErrorLocked(s.ptr, st, "webr_session_poll_once failed")
	}
	return nil
}

// LastError returns the last structured error recorded on this Session.
func (s *Session) LastError() *Error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return nil
	}
	return readLastErrorLocked(s.ptr)
}

// Close releases the underlying webr_session_t handle. Safe to call multiple times.
func (s *Session) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr != 0 {
		api.sessionDestroy(s.ptr)
		s.ptr = 0
	}
	return nil
}

// Page wraps a webr_page_t* handle.
type Page struct {
	mu      sync.Mutex
	session *Session
	ptr     uintptr
}

// NewPage creates a new WebR Page attached to the given Session.
func NewPage(session *Session) (*Page, error) {
	if session == nil {
		return nil, &Error{Code: ErrInvalidArg, Message: "session is nil"}
	}
	session.mu.Lock()
	defer session.mu.Unlock()
	if session.ptr == 0 {
		return nil, ErrClosed
	}
	var out uintptr
	st := Status(api.pageCreate(session.ptr, &out))
	if st != StatusOK {
		return nil, sessionErrorLocked(session.ptr, st, "webr_page_create failed")
	}
	return &Page{session: session, ptr: out}, nil
}

// LoadHTML loads an offline HTML buffer into the Page with the specified base URL.
func (p *Page) LoadHTML(html []byte, baseURL string) error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return ErrClosed
	}
	hptr, hlen := bytesPtrLen(html)
	var (
		bptr *byte
		bbuf []byte
	)
	if baseURL != "" {
		bptr, bbuf = toCString(baseURL)
	}
	st := Status(api.pageLoadHTML(p.ptr, hptr, hlen, bptr))
	runtime.KeepAlive(html)
	runtime.KeepAlive(bbuf)
	if st != StatusOK {
		return p.sessionError(st, "webr_page_load_html failed")
	}
	return nil
}

// Navigate fetches and loads url into the Page. Pass nil for default navigation options.
func (p *Page) Navigate(url string, opts *NavOpts) error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return ErrClosed
	}
	uptr, ubuf := toCString(url)
	var (
		copts *cWebrNavOpts
		tmp   cWebrNavOpts
		wbuf  []byte
	)
	if opts != nil {
		api.navOptsInit(&tmp)
		tmp.tierPolicy = int32(opts.TierPolicy)
		if opts.WaitUntil != "" {
			tmp.waitUntil, wbuf = toCString(opts.WaitUntil)
		}
		if opts.TimeoutMs > 0 {
			tmp.timeoutMs = opts.TimeoutMs
		}
		tmp.loadStylesheets = opts.LoadStylesheets
		copts = &tmp
	}

	st := Status(api.pageNavigate(p.ptr, uptr, copts))
	runtime.KeepAlive(ubuf)
	runtime.KeepAlive(wbuf)
	runtime.KeepAlive(&tmp)
	if st != StatusOK {
		return p.sessionError(st, "webr_page_navigate failed")
	}
	return nil
}

// Snapshot wraps a Track A zero-copy webr_snapshot_t* handle.
type Snapshot struct {
	mu  sync.Mutex
	ptr uintptr
}

// Snapshot captures a Track A binary APIR snapshot handle. Pass nil for default options.
func (p *Page) Snapshot(opts *SnapshotOpts) (*Snapshot, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return nil, ErrClosed
	}
	copts, tmp, keep := buildSnapshotOpts(opts)
	var out uintptr
	st := Status(api.pageSnapshot(p.ptr, copts, &out))
	runtime.KeepAlive(keep)
	runtime.KeepAlive(tmp)
	if st != StatusOK {
		return nil, p.sessionError(st, "webr_page_snapshot failed")
	}
	return &Snapshot{ptr: out}, nil
}

// DOMEpoch returns the snapshot's DOM epoch counter.
func (s *Snapshot) DOMEpoch() uint64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return 0
	}
	return api.snapshotDomEpoch(s.ptr)
}

// NodeCount returns the number of semantic APIR nodes in the snapshot.
func (s *Snapshot) NodeCount() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return 0
	}
	return int(api.snapshotNodeCount(s.ptr))
}

// Node returns the APIR node at index idx.
func (s *Snapshot) Node(idx int) (AgentNode, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 || idx < 0 {
		return AgentNode{}, false
	}
	var view cWebrAgentNodeView
	if !api.snapshotGetNode(s.ptr, uintptr(idx), &view) {
		return AgentNode{}, false
	}
	return AgentNode{
		SourceNode:   view.sourceNode,
		RefID:        view.refID,
		ParentIdx:    view.parentIdx,
		FirstChild:   view.firstChild,
		NextSibling:  view.nextSibling,
		Role:         Role(view.role),
		HeadingLevel: view.headingLevel,
		Actions:      view.actions,
		States:       view.states,
		Name:         strViewToGo(view.name),
		Value:        strViewToGo(view.value),
		Text:         strViewToGo(view.text),
	}, true
}

// ToJSON serializes the snapshot handle to APIR v1 JSON.
func (s *Snapshot) ToJSON() (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr == 0 {
		return "", ErrClosed
	}
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.snapshotToJSON(s.ptr, &buf))
	if st != StatusOK {
		return "", &Error{Code: st, Message: "webr_snapshot_to_json failed"}
	}
	return bufToString(&buf), nil
}

// Close releases the underlying webr_snapshot_t handle. Safe to call multiple times.
func (s *Snapshot) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr != 0 {
		api.snapshotDestroy(s.ptr)
		s.ptr = 0
	}
	return nil
}

// SnapshotJSON projects the current DOM into an APIR JSON snapshot.
// Pass nil for default snapshot options.
func (p *Page) SnapshotJSON(opts *SnapshotOpts) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return "", ErrClosed
	}
	copts, tmp, keep := buildSnapshotOpts(opts)
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.pageSnapshotJSON(p.ptr, copts, &buf))
	runtime.KeepAlive(keep)
	runtime.KeepAlive(tmp)
	if st != StatusOK {
		return "", p.sessionError(st, "webr_page_snapshot_json failed")
	}
	return bufToString(&buf), nil
}

// ActJSON executes a renderless semantic or browser-input action described as JSON.
func (p *Page) ActJSON(actionJSON []byte) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return "", ErrClosed
	}
	aptr, alen := bytesPtrLen(actionJSON)
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.pageActJSON(p.ptr, aptr, alen, &buf))
	runtime.KeepAlive(actionJSON)
	if st != StatusOK {
		return "", p.sessionError(st, "webr_page_act_json failed")
	}
	return bufToString(&buf), nil
}

// CallTool invokes a registered W3C WebMCP tool on the Page.
func (p *Page) CallTool(toolName string, argsJSON []byte, allowConsequential bool) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return "", ErrClosed
	}
	nptr, nbuf := toCString(toolName)
	aptr, alen := bytesPtrLen(argsJSON)
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.pageCallTool(p.ptr, nptr, aptr, alen, allowConsequential, &buf))
	runtime.KeepAlive(nbuf)
	runtime.KeepAlive(argsJSON)
	if st != StatusOK {
		return "", p.sessionError(st, "webr_page_call_tool failed")
	}
	return bufToString(&buf), nil
}

// EvalJS evaluates JavaScript in the Page's QuickJS-NG context and returns the JSON result.
func (p *Page) EvalJS(script string) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return "", ErrClosed
	}
	sb := []byte(script)
	sptr, slen := bytesPtrLen(sb)
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.pageEvalJS(p.ptr, sptr, slen, &buf))
	runtime.KeepAlive(sb)
	if st != StatusOK {
		return "", p.sessionError(st, "webr_page_eval_js failed")
	}
	return bufToString(&buf), nil
}

// ExportHandoff exports a Tier-2 browser escalation handoff bundle as JSON.
func (p *Page) ExportHandoff(includeSecrets bool) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr == 0 {
		return "", ErrClosed
	}
	var buf cWebrBuf
	defer api.bufFree(&buf)
	st := Status(api.pageExportHandoff(p.ptr, includeSecrets, &buf))
	if st != StatusOK {
		return "", p.sessionError(st, "webr_page_export_handoff failed")
	}
	return bufToString(&buf), nil
}

// Close releases the underlying webr_page_t handle. Safe to call multiple times.
func (p *Page) Close() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ptr != 0 {
		api.pageDestroy(p.ptr)
		p.ptr = 0
	}
	return nil
}

func (p *Page) sessionError(st Status, fallback string) error {
	if p.session == nil {
		return &Error{Code: st, Message: fallback}
	}
	p.session.mu.Lock()
	defer p.session.mu.Unlock()
	return sessionErrorLocked(p.session.ptr, st, fallback)
}

func buildSnapshotOpts(opts *SnapshotOpts) (*cWebrSnapshotOpts, *cWebrSnapshotOpts, [][]byte) {
	if opts == nil {
		return nil, nil, nil
	}
	tmp := new(cWebrSnapshotOpts)
	api.snapshotOptsInit(tmp)
	var keep [][]byte
	if opts.Mode != "" {
		p, b := toCString(opts.Mode)
		keep = append(keep, b)
		tmp.mode = p
	}
	tmp.sinceEpoch = opts.SinceEpoch
	if opts.ScopeRef != "" {
		p, b := toCString(opts.ScopeRef)
		keep = append(keep, b)
		tmp.scopeRef = p
	}
	if opts.MaxNodes > 0 {
		tmp.maxNodes = opts.MaxNodes
	}
	if opts.MaxTextChars > 0 {
		tmp.maxTextChars = opts.MaxTextChars
	}
	tmp.includeForms = opts.IncludeForms
	tmp.includeStructuredData = opts.IncludeStructuredData
	tmp.includeTools = opts.IncludeTools
	return tmp, tmp, keep
}

func readLastErrorLocked(sess uintptr) *Error {
	if sess == 0 {
		return nil
	}
	info := api.sessionLastError(sess)
	if info == nil {
		return nil
	}
	return &Error{
		Code:             Status(info.code),
		EscalationReason: EscalationReason(info.escalationReason),
		HTTPStatus:       info.httpStatus,
		Message:          cStrToGo(info.message),
		DetailJSON:       cStrToGo(info.detailJSON),
	}
}

func sessionErrorLocked(sess uintptr, st Status, fallback string) *Error {
	info := readLastErrorLocked(sess)
	if info != nil && (info.Code == st || info.Message != "") {
		info.Code = st
		if info.Message == "" {
			info.Message = fallback
		}
		return info
	}
	return &Error{Code: st, Message: fallback}
}

func toCString(s string) (*byte, []byte) {
	b := make([]byte, len(s)+1)
	copy(b, s)
	return &b[0], b
}

func bytesPtrLen(b []byte) (*byte, uintptr) {
	if len(b) == 0 {
		return nil, 0
	}
	return &b[0], uintptr(len(b))
}

func bufToString(buf *cWebrBuf) string {
	if buf == nil || buf.data == nil || buf.len == 0 {
		return ""
	}
	return string(unsafe.Slice(buf.data, int(buf.len)))
}

func strViewToGo(v cWebrStrView) string {
	if v.ptr == nil || v.len == 0 {
		return ""
	}
	return string(unsafe.Slice(v.ptr, int(v.len)))
}

func cStrToGo(p *byte) string {
	if p == nil {
		return ""
	}
	const maxLen = 1 << 20
	var n int
	for n < maxLen {
		if *(*byte)(unsafe.Add(unsafe.Pointer(p), n)) == 0 {
			break
		}
		n++
	}
	if n == 0 {
		return ""
	}
	return string(unsafe.Slice(p, n))
}
