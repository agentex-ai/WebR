/**
 * TypeScript definitions for `@agentex-ai/webr` (WebR C11 ABI v1.0).
 */

export declare const Status: Readonly<{
  OK: 0;
  ERR_INVALID_ARG: 1;
  ERR_OOM: 2;
  ERR_RESOURCE_LIMIT: 3;
  ERR_TIMEOUT: 4;
  ERR_CANCELLED: 5;
  ERR_NETWORK: 6;
  ERR_SSRF_BLOCKED: 7;
  ERR_POLICY_DENIED: 8;
  ERR_STALE_NODE: 9;
  ERR_NOT_FOUND: 10;
  ERR_AMBIGUOUS_TARGET: 11;
  ERR_NOT_VISIBLE: 12;
  ERR_DISABLED: 13;
  ERR_JS_EXCEPTION: 14;
  STATUS_CONFIRMATION_REQ: 15;
  STATUS_ESCALATION_REQUIRED: 16;
  ERR_INTERNAL: 255;
}>;
export type StatusCode = (typeof Status)[keyof typeof Status];

export declare const TierPolicy: Readonly<{
  AUTO: 0;
  ZERO_ONLY: 1;
  FORCE_JS: 2;
}>;
export type TierPolicyValue = (typeof TierPolicy)[keyof typeof TierPolicy];

export declare const EscalationReason: Readonly<{
  NONE: 0;
  CHALLENGE: 1;
  CANVAS_UI: 2;
  AUTH_POPUP: 3;
  MISSING_API: 4;
  JS_CRASH: 5;
}>;
export type EscalationReasonValue =
  (typeof EscalationReason)[keyof typeof EscalationReason];

export interface WebrError extends Error {
  status?: StatusCode;
  statusName?: string;
  escalationReason?: EscalationReasonValue;
  httpStatus?: number;
  detailJson?: string;
}

export interface SessionErrorInfo {
  code: StatusCode;
  escalationReason: EscalationReasonValue;
  httpStatus: number;
  message: string;
  detailJson: string;
}

export interface EngineOptions {
  /** Optional override path to a custom `libwebr` shared library (ignored by statically linked prebuilds). */
  libPath?: string;
  userAgent?: string;
  caBundlePath?: string;
  proxyUrl?: string;
  /** Default `true` (SSRF guard blocking loopback/RFC1918/link-local targets). */
  blockPrivateIps?: boolean;
  /** Default 32 MiB. */
  defaultJsMemLimit?: number;
  /** Default 24 MiB. */
  defaultDocMemLimit?: number;
  /** Default 15000 ms. */
  defaultTimeoutMs?: number;
}

export interface NavigateOptions {
  tierPolicy?: TierPolicyValue;
  waitUntil?: "domcontentloaded" | "load" | "networkidle";
  timeoutMs?: number;
  loadStylesheets?: boolean;
}

export interface SnapshotOptions {
  mode?: "full" | "interactive_only" | "reader";
  /** `0` for full snapshot; `> 0` for delta APIR since epoch. */
  sinceEpoch?: number;
  scopeRef?: string;
  maxNodes?: number;
  maxTextChars?: number;
  includeForms?: boolean;
  includeStructuredData?: boolean;
  includeTools?: boolean;
}

export interface ApirPageMeta {
  url: string;
  title: string;
  http_status: number;
  dom_epoch: number;
  [key: string]: unknown;
}

export interface ApirNode {
  ref: string;
  role: string;
  name?: string;
  value?: string;
  text?: string;
  actions?: string[];
  states?: string[];
  children?: string[];
  [key: string]: unknown;
}

export interface ApirSnapshot {
  apir_version: string;
  page: ApirPageMeta;
  nodes: ApirNode[];
  forms?: unknown[];
  structured_data?: unknown[];
  tools?: unknown[];
  [key: string]: unknown;
}

export interface ActionLocator {
  ref?: string;
  role?: string;
  name?: string;
  selector?: string;
  index?: number;
}

export interface ActionCommand {
  op: "click" | "fill" | "select" | "check" | "uncheck" | "submit" | "focus" | "expand" | string;
  locator: ActionLocator;
  value?: string;
  mode?: "auto" | "semantic" | "browser_input";
  [key: string]: unknown;
}

export interface ActionResult {
  ok: boolean;
  mode?: string;
  op?: string;
  node_ref?: string;
  navigated?: boolean;
  dom_epoch?: number;
  url?: string;
  [key: string]: unknown;
}

/** Return the WebR runtime version string reported by `webr_version_string()`. */
export declare function version(): string;

/** Optionally pre-load a custom `libwebr` shared library path. */
export declare function loadLibrary(libPath?: string): string;

/** Return the absolute path to the prebuilt standalone `webrd` / `webrd.exe` executable. */
export declare function binaryPath(): string;

/** Return the absolute path to the prebuilt `webr_addon.node` native module. */
export declare function addonPath(): string;

/** Return the expected platform optionalDependency package name for the current OS/CPU, or `null`. */
export declare function platformPackageName(): string | null;

export declare class Page {
  constructor(session: Session);
  readonly closed: boolean;
  loadHtml(html: string | Buffer, baseUrl?: string): void;
  navigate(url: string, options?: NavigateOptions): void;
  snapshotJson(options?: SnapshotOptions): string;
  snapshot(options?: SnapshotOptions): ApirSnapshot;
  actJson(action: string | Buffer | ActionCommand): string;
  act(action: string | Buffer | ActionCommand): ActionResult;
  callTool(
    toolName: string,
    args?: string | Buffer | Record<string, unknown>,
    allowConsequential?: boolean
  ): string;
  evalJs(script: string | Buffer): string;
  exportHandoff(includeSecrets?: boolean): string;
  close(): void;
  destroy(): void;
  [Symbol.dispose](): void;
}

export declare class Session {
  constructor(engine: Engine);
  readonly closed: boolean;
  newPage(): Page;
  createPage(): Page;
  cancel(): void;
  exportState(includeSecrets?: boolean): string;
  importState(state: string | Buffer | Record<string, unknown>): void;
  addIdentityGrant(grant: string | Buffer | Record<string, unknown>): void;
  lastError(): SessionErrorInfo | null;
  close(): void;
  destroy(): void;
  [Symbol.dispose](): void;
}

export declare class Engine {
  constructor(options?: EngineOptions);
  readonly version: string;
  readonly closed: boolean;
  newSession(): Session;
  createSession(): Session;
  close(): void;
  destroy(): void;
  [Symbol.dispose](): void;
}

declare const defaultExport: {
  Status: typeof Status;
  TierPolicy: typeof TierPolicy;
  EscalationReason: typeof EscalationReason;
  Engine: typeof Engine;
  Session: typeof Session;
  Page: typeof Page;
  version: typeof version;
  loadLibrary: typeof loadLibrary;
  binaryPath: typeof binaryPath;
  addonPath: typeof addonPath;
  platformPackageName: typeof platformPackageName;
};

export default defaultExport;
