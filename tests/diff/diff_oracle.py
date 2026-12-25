#!/usr/bin/env python3
"""WebR M4 Differential Testing Oracle (RFC-0005 §3).

Drives ``libwebr.so`` (via ``bindings/python/webr.py``) against a built-in
deterministic multi-page local HTTP/1.1 fixture server and compares WebR's
APIR snapshots, form submission payloads, and SPA DOM mutations against:

  1. Deterministic ground-truth accessibility & payload expectation manifests
     (always executes; zero external binary dependencies).
  2. Live Headless Chromium via CDP ``Accessibility.getFullAXTree`` and network
     form submission parity (automatically enabled when ``chromium``,
     ``google-chrome``, or ``chromium-browser`` is on ``PATH``, or when
     ``--chromium <path>`` is passed).

Asserts all RFC-0005 §3 KPI gates:
  - Interactive Control Recall       >= 95.0%
  - Hidden Node False Positive Rate  <= 1.0%
  - Form Submission Equivalence      == 100.0%
  - HTML -> APIR Byte & Token Compression Ratio
  - Navigate + Snapshot Latency (ms) & Process RSS (MB)
"""

from __future__ import annotations

import argparse
import base64
from dataclasses import dataclass, field
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import resource
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple
import urllib.parse
import urllib.request

# Resolve repo root and import zero-dependency Python ctypes binding.
REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "bindings" / "python"))

import webr  # noqa: E402


# ============================================================================
# KPI Thresholds (RFC-0005 §3)
# ============================================================================

MIN_INTERACTIVE_RECALL_PCT = 95.0
MAX_HIDDEN_FP_RATE_PCT = 1.0
REQUIRED_FORM_EQUIVALENCE_PCT = 100.0

INTERACTIVE_ROLES = frozenset(
    {
        "link",
        "button",
        "textbox",
        "searchbox",
        "password",
        "checkbox",
        "radio",
        "combobox",
        "tab",
        "menuitem",
        "generic_interactive",
    }
)


# ============================================================================
# Deterministic Local Fixture Content & Ground-Truth Manifests
# ============================================================================

ARTICLE_CSS = """\
/* External stylesheet loaded by Fixture 1 */
body { font-family: system-ui, sans-serif; color: #111827; margin: 0; }
.layout-shell { max-width: 1120px; margin: 0 auto; padding: 24px; }
.drawer-hidden { display: none; }
.vis-shell { visibility: hidden; }
.vis-recovered { visibility: visible; }
.ghost-block { opacity: 0; }
"""


def _build_fixture_1_article_html() -> str:
    """Multi-section SSR technical article with realistic markup & hidden drawers."""
    # Realistic decorative SVG icons & multi-layer SSR wrappers reflect real
    # Wikipedia/MDN/documentation HTML so compression ratios are measured fairly.
    deco_svg = (
        '<svg class="icon-deco" aria-hidden="true" width="16" height="16" '
        'viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2">'
        '<path d="M4 6h16M4 12h16M4 18h16"></path>'
        '<circle cx="12" cy="12" r="9"></circle>'
        "</svg>"
    )

    sections = [
        (
            "architecture",
            "1. Dual-Tier Execution Architecture",
            "WebR separates deterministic HTML and CSS projection (Tier 0) from "
            "sandboxed QuickJS-NG script execution (Tier 1). Static and server-rendered "
            "pages complete without instantiating a JavaScript runtime, keeping steady-state "
            "latency in the low milliseconds and memory footprint under a few megabytes.",
            "Every DOM node is indexed through a 64-bit generational handle so stale "
            "references fail safely instead of triggering undefined behavior.",
        ),
        (
            "apir",
            "2. Semantic Folding & APIR Projection",
            "Instead of constructing a pixel display list, WebR compiles the live DOM "
            "into an Agent Page Intermediate Representation (APIR). Transparent wrapper "
            "containers are flattened while preserving landmarks, headings, prose, forms, "
            "and every actionable control with its computed Accessible Name.",
            "Minimal CSS visibility evaluation prunes display:none, hidden, aria-hidden, "
            "and opacity:0 subtrees while faithfully recovering visibility:visible descendants.",
        ),
        (
            "security",
            "3. Governance, SSRF Pinning & Isolation",
            "Built-in private-IP blocking prevents server-side request forgery by default. "
            "Host integrations can register URL arbitration policies, credential relay "
            "hooks, and confirmation gates for consequential WebMCP tool invocations.",
            "Hidden CSRF tokens are represented only by presence metadata in snapshots "
            "and never echoed back into LLM context windows.",
        ),
        (
            "verification",
            "4. Differential Oracle & Binary Size Gates",
            "Continuous verification compares WebR APIR output against deterministic "
            "accessibility expectations and Headless Chromium CDP AXTree snapshots, "
            "tracking interactive recall, hidden-node false positives, form payload "
            "equivalence, and token compression ratio.",
            "Strict C11 release builds enforce binary size ceilings and zero symbol leakage.",
        ),
    ]

    section_html_parts: List[str] = []
    for sec_id, heading, p1, p2 in sections:
        # Realistic nested SSR layout containers, utility classes, comments, data attrs
        block = f"""
        <!-- section:{sec_id} start -->
        <div class="section-outer-frame section-frame--{sec_id}" data-module="article-section" data-section-id="{sec_id}" data-track-impression="true" data-hydrate-priority="low">
          <div class="section-grid-container grid-cols-12 gap-6 px-4 py-6 border-b border-gray-200">
            <div class="section-content-col col-span-10 space-y-4">
              <section id="{sec_id}" aria-labelledby="hdr-{sec_id}">
                <div class="heading-bar flex items-center gap-2">
                  <span class="heading-icon-wrap">{deco_svg}</span>
                  <h2 id="hdr-{sec_id}" class="text-2xl font-semibold tracking-tight">{heading}</h2>
                </div>
                <div class="prose-wrapper text-base leading-7 text-slate-800">
                  <div class="prose-inner" data-reading-block="primary">
                    <p class="lead-paragraph">{p1}</p>
                    <p class="detail-paragraph">{p2}</p>
                  </div>
                </div>
              </section>
            </div>
          </div>
        </div>
        <!-- section:{sec_id} end -->
        """
        section_html_parts.append(block)

    # Extra realistic decorative hidden drawers (external CSS, inline CSS, aria-hidden, [hidden], opacity:0)
    hidden_drawers_html = f"""
    <!-- Hidden Drawer 1: external stylesheet display:none -->
    <div class="drawer-hidden" data-drawer="mobile-nav" role="region" aria-label="Collapsed Mobile Menu">
      <div class="drawer-inner-wrap">
        <h3>CANARY_EXT_CSS_HEADING</h3>
        <p>CANARY_DISPLAY_NONE_EXT secret drawer text that must be pruned completely.</p>
        <ul>
          <li><a href="/hidden/ext-1">Hidden External Link One</a></li>
          <li><a href="/hidden/ext-2">Hidden External Link Two</a></li>
        </ul>
        <button type="button">Hidden External Button</button>
      </div>
    </div>

    <!-- Hidden Drawer 2: inline style display:none -->
    <div style="display: none;" data-drawer="promo-banner">
      <div class="promo-shell">
        <p>CANARY_DISPLAY_NONE_INLINE seasonal banner content.</p>
        <a href="/hidden/inline-promo">Hidden Inline Promo Link</a>
        <button type="button">Hidden Inline Dismiss Button</button>
      </div>
    </div>

    <!-- Hidden Drawer 3: aria-hidden="true" -->
    <div aria-hidden="true" class="sr-decorative-panel" data-drawer="aria-hidden">
      <div class="aria-hidden-inner">
        <p>CANARY_ARIA_HIDDEN decorative screen-reader-hidden notice.</p>
        <a href="/hidden/aria-link">Hidden Aria Link</a>
        <button type="button">Hidden Aria Button</button>
      </div>
    </div>

    <!-- Hidden Drawer 4: HTML [hidden] attribute -->
    <section hidden class="html-hidden-panel" data-drawer="attr-hidden">
      <p>CANARY_HIDDEN_ATTR dormant panel content.</p>
      <a href="/hidden/attr-link">Hidden Attr Link</a>
      <button type="button">Hidden Attr Button</button>
    </section>

    <!-- Hidden Drawer 5: opacity:0 -->
    <div class="ghost-block" data-drawer="opacity-zero">
      <p>CANARY_OPACITY_ZERO transparent trap text.</p>
      <button type="button">Hidden Opacity Button</button>
    </div>

    <!-- Visibility:hidden parent with visibility:visible recovered descendants -->
    <div class="vis-shell" data-drawer="vis-recovery">
      <div class="vis-shell-inner">
        <p>CANARY_VIS_HIDDEN_PARENT invisible parent text that must not leak.</p>
        <span class="vis-note">CANARY_VIS_HIDDEN_SIBLING also invisible.</span>
        <button type="button" class="vis-recovered">Recovered Visible Action</button>
        <a href="/article?section=appendix" class="vis-recovered">Recovered Appendix Link</a>
      </div>
    </div>
    """

    # Realistic critical CSS block, meta tags, collapsed mega-menu & SVG sprite bank
    # representative of production SSR documentation/encyclopedia pages (RFC-0005 §1.1).
    critical_css_rules = "\n".join(
        [
            f"    .doc-col-{i} {{ display: flex; flex-direction: column; gap: {(i % 6) + 4}px; "
            f"padding: {(i % 4) * 4}px {(i % 5) * 4}px; border-radius: {i % 8}px; "
            f"background-color: rgba(248, 250, 252, 0.{(i % 9) + 1}); color: #0f172a; "
            f"box-shadow: 0 1px {(i % 4) + 1}px rgba(15, 23, 42, 0.06); }}"
            for i in range(1, 181)
        ]
    )
    boilerplate_meta = "\n".join(
        [
            f'  <meta name="x-build-chunk-{i}" content="sha256-000000000000000000000000000000000000000000000000000000000000{i:04d}">'
            for i in range(1, 41)
        ]
    )
    hidden_svg_sprites = "\n".join(
        [
            f'  <svg aria-hidden="true" style="display:none" id="sprite-{i}" viewBox="0 0 64 64">'
            f'<g fill="none" stroke="currentColor" stroke-width="1.5"><path d="M0 {i} L64 {i} M{i} 0 L{i} 64 C10 20 30 40 50 10 Z"></path>'
            f'<rect x="2" y="2" width="60" height="60" rx="8"></rect><circle cx="32" cy="32" r="{(i % 20) + 4}"></circle></g></svg>'
            for i in range(1, 61)
        ]
    )
    mega_menu_items = "\n".join(
        [
            f'        <li class="mega-item" data-cat="{i}"><a href="/hidden/mega-{i}">Collapsed Mega Menu Item {i}</a></li>'
            for i in range(1, 41)
        ]
    )

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>WebR Technical Architecture Overview</title>
  <link rel="canonical" href="/article">
  <link rel="stylesheet" href="/styles/article.css">
  <meta property="og:title" content="WebR Technical Architecture Overview">
  <meta property="og:type" content="article">
{boilerplate_meta}
  <style>
{critical_css_rules}
  </style>
  <script type="application/ld+json">
  {{
    "@context": "https://schema.org",
    "@type": "TechArticle",
    "headline": "WebR Technical Architecture Overview",
    "version": "1.0"
  }}
  </script>
</head>
<body class="theme-light antialiased bg-white text-slate-900" data-app="webr-docs" data-env="fixture">
  <div class="sprite-bank" aria-hidden="true" style="display:none">
{hidden_svg_sprites}
  </div>
  <div class="drawer-hidden" data-drawer="mega-menu">
    <ul>
{mega_menu_items}
    </ul>
  </div>
  <div class="page-chrome-outer">
    <div class="page-chrome-inner">
      <header class="site-header sticky top-0 border-b bg-white/95" role="banner">
        <div class="header-inner flex items-center justify-between px-6 py-4">
          <div class="brand-slot">
            <a href="/article" class="brand-link font-bold">WebR Documentation</a>
          </div>
          <nav aria-label="Primary Navigation" class="primary-nav flex gap-4">
            <div class="nav-item-wrap"><a href="#architecture" class="nav-link">{deco_svg}Architecture</a></div>
            <div class="nav-item-wrap"><a href="#apir" class="nav-link">{deco_svg}APIR Model</a></div>
            <div class="nav-item-wrap"><a href="#security" class="nav-link">{deco_svg}Security</a></div>
            <div class="nav-item-wrap"><a href="#verification" class="nav-link">{deco_svg}Verification</a></div>
            <div class="nav-item-wrap"><a href="/complex-form" class="nav-link">{deco_svg}Workspace Form</a></div>
            <div class="nav-item-wrap"><a href="/spa" class="nav-link">{deco_svg}Interactive SPA</a></div>
          </nav>
        </div>
      </header>

      <div class="layout-shell">
        <div class="layout-row">
          <main id="content" class="main-column">
            <article class="doc-article" data-article-id="webr-arch-v1">
              <div class="article-hero-wrapper">
                <div class="article-hero-inner">
                  <h1 class="article-title">WebR Technical Architecture Overview</h1>
                  <p class="article-subtitle">Renderless C11 web runtime designed for AI agents with deterministic APIR projection.</p>
                  <div class="hero-actions flex gap-3">
                    <div class="btn-slot"><button type="button" id="btn-toc" class="btn-secondary">Toggle Summary</button></div>
                    <div class="btn-slot"><button type="button" id="btn-export" class="btn-primary">Export Reference</button></div>
                    <div class="btn-slot"><a href="/article?format=print" class="btn-link">Printable View</a></div>
                  </div>
                </div>
              </div>

              {"".join(section_html_parts)}

              {hidden_drawers_html}
            </article>
          </main>
        </div>
      </div>

      <footer class="site-footer border-t py-6 px-6" role="contentinfo">
        <div class="footer-wrap">
          <p>WebR Specification Suite — Deterministic Local Fixture.</p>
          <a href="/article?section=changelog" class="footer-link">Release Changelog</a>
        </div>
      </footer>
    </div>
  </div>
</body>
</html>
"""


FIXTURE_1_HTML = _build_fixture_1_article_html()

FIXTURE_2_FORM_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <title>Workspace Provisioning Form</title>
  <style>
    .hidden-helper { display: none; }
  </style>
</head>
<body>
  <main>
    <h1>Create Agent Workspace</h1>
    <p>Configure your workspace profile and billing preferences.</p>

    <div class="hidden-helper">
      <p>CANARY_FORM_HIDDEN_TEXT</p>
      <button type="button">Hidden Form Helper Button</button>
    </div>

    <form id="workspace-form" action="/form/submit" method="POST">
      <input type="hidden" name="_csrf" value="tok_m4_oracle_9c3e1a">

      <div class="field-group">
        <label for="f-name">Full Name</label>
        <input id="f-name" type="text" name="full_name" required>
      </div>

      <div class="field-group">
        <label for="f-email">Work Email</label>
        <input id="f-email" type="email" name="email" required>
      </div>

      <div class="field-group">
        <label for="f-pass">Account Password</label>
        <input id="f-pass" type="password" name="password" required>
      </div>

      <div class="field-group">
        <label for="f-tier">Subscription Tier</label>
        <select id="f-tier" name="tier">
          <option value="starter" selected>Starter</option>
          <option value="pro">Pro</option>
          <option value="enterprise">Enterprise</option>
        </select>
      </div>

      <fieldset>
        <legend>Billing Cycle</legend>
        <label for="r-monthly">Monthly Billing</label>
        <input id="r-monthly" type="radio" name="billing" value="monthly" checked>
        <label for="r-annual">Annual Billing</label>
        <input id="r-annual" type="radio" name="billing" value="annual">
      </fieldset>

      <div class="field-group">
        <label for="f-terms">Accept Terms</label>
        <input id="f-terms" type="checkbox" name="accept_terms" value="yes">
      </div>

      <div class="field-group">
        <label for="f-news">Weekly Digest</label>
        <input id="f-news" type="checkbox" name="newsletter" value="yes">
      </div>

      <div class="field-group">
        <label for="f-notes">Deployment Notes</label>
        <textarea id="f-notes" name="notes"></textarea>
      </div>

      <button id="submit-btn" type="submit" name="submit_action" value="create_workspace">Create Workspace</button>
    </form>
  </main>
</body>
</html>
"""

FIXTURE_3_SPA_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <title>Dynamic Task SPA</title>
  <style>
    .spa-hidden { display: none; }
  </style>
</head>
<body>
  <div id="root"></div>
  <script>
    (function () {
      var root = document.getElementById('root');
      var state = {
        nextId: 3,
        tasks: [
          { id: 1, title: 'Audit APIR', done: false },
          { id: 2, title: 'Verify Forms', done: false }
        ]
      };

      function buildShell() {
        root.innerHTML =
          '<main>' +
            '<h1>Interactive Task Board</h1>' +
            '<p id="status-line"></p>' +
            '<div class="spa-hidden" aria-hidden="true">' +
              '<p>CANARY_SPA_HIDDEN_TEXT</p>' +
              '<button type="button">Hidden SPA Admin Button</button>' +
            '</div>' +
            '<div class="composer">' +
              '<input id="task-input" type="text" aria-label="New task title" placeholder="Enter task title">' +
              '<button id="add-task-btn" type="button">Add Task</button>' +
              '<button id="reset-filter-btn" type="button">Refresh Summary</button>' +
            '</div>' +
            '<ul id="task-list"></ul>' +
          '</main>';

        var inp = document.getElementById('task-input');
        inp._valueTracker = {
          _v: '',
          getValue: function () { return this._v; },
          setValue: function (v) { this._v = v; }
        };

        document.getElementById('add-task-btn').addEventListener('click', function () {
          var title = (inp.value || '').trim();
          if (!title) return;
          state.tasks.push({ id: state.nextId++, title: title, done: false });
          inp.value = '';
          renderList();
        });

        document.getElementById('reset-filter-btn').addEventListener('click', function () {
          renderList();
        });

        var listEl = document.getElementById('task-list');
        listEl.addEventListener('click', function (ev) {
          var t = ev.target;
          if (!t || !t.getAttribute) return;
          var delId = t.getAttribute('data-del-id');
          if (delId) {
            var num = parseInt(delId, 10);
            state.tasks = state.tasks.filter(function (x) { return x.id !== num; });
            renderList();
          }
        });

        listEl.addEventListener('change', function (ev) {
          var t = ev.target;
          if (!t || !t.getAttribute) return;
          var chkId = t.getAttribute('data-chk-id');
          if (chkId) {
            var num = parseInt(chkId, 10);
            for (var i = 0; i < state.tasks.length; i++) {
              if (state.tasks[i].id === num) {
                state.tasks[i].done = !!t.checked;
              }
            }
            updateStatus();
          }
        });

        renderList();
      }

      function updateStatus() {
        var doneCount = 0;
        for (var i = 0; i < state.tasks.length; i++) {
          if (state.tasks[i].done) doneCount++;
        }
        var st = document.getElementById('status-line');
        if (st) {
          st.textContent = 'Tasks: ' + state.tasks.length + ' total, ' + doneCount + ' completed';
        }
      }

      function renderList() {
        var listEl = document.getElementById('task-list');
        listEl.innerHTML = '';
        for (var i = 0; i < state.tasks.length; i++) {
          var item = state.tasks[i];
          var li = document.createElement('li');
          li.setAttribute('data-task-id', String(item.id));

          var cb = document.createElement('input');
          cb.setAttribute('type', 'checkbox');
          cb.setAttribute('aria-label', 'Complete ' + item.title);
          cb.setAttribute('data-chk-id', String(item.id));
          if (item.done) cb.checked = true;

          var span = document.createElement('span');
          span.textContent = item.title;

          var btn = document.createElement('button');
          btn.setAttribute('type', 'button');
          btn.setAttribute('data-del-id', String(item.id));
          btn.textContent = 'Delete ' + item.title;

          li.appendChild(cb);
          li.appendChild(span);
          li.appendChild(btn);
          listEl.appendChild(li);
        }
        updateStatus();
      }

      buildShell();
    })();
  </script>
</body>
</html>
"""


@dataclass(frozen=True)
class ExpectedControl:
    role: str
    name: str


@dataclass(frozen=True)
class FixtureManifest:
    fixture_id: str
    path: str
    title: str
    raw_html: str
    expected_interactive: Tuple[ExpectedControl, ...]
    forbidden_hidden: Tuple[str, ...]
    expected_headings: Tuple[str, ...]


FIXTURE_1_MANIFEST = FixtureManifest(
    fixture_id="fixture1_ssr_article",
    path="/article",
    title="WebR Technical Architecture Overview",
    raw_html=FIXTURE_1_HTML,
    expected_interactive=(
        ExpectedControl("link", "WebR Documentation"),
        ExpectedControl("link", "Architecture"),
        ExpectedControl("link", "APIR Model"),
        ExpectedControl("link", "Security"),
        ExpectedControl("link", "Verification"),
        ExpectedControl("link", "Workspace Form"),
        ExpectedControl("link", "Interactive SPA"),
        ExpectedControl("button", "Toggle Summary"),
        ExpectedControl("button", "Export Reference"),
        ExpectedControl("link", "Printable View"),
        ExpectedControl("button", "Recovered Visible Action"),
        ExpectedControl("link", "Recovered Appendix Link"),
        ExpectedControl("link", "Release Changelog"),
    ),
    forbidden_hidden=(
        "CANARY_EXT_CSS_HEADING",
        "CANARY_DISPLAY_NONE_EXT",
        "Hidden External Link One",
        "Hidden External Link Two",
        "Hidden External Button",
        "CANARY_DISPLAY_NONE_INLINE",
        "Hidden Inline Promo Link",
        "Hidden Inline Dismiss Button",
        "CANARY_ARIA_HIDDEN",
        "Hidden Aria Link",
        "Hidden Aria Button",
        "CANARY_HIDDEN_ATTR",
        "Hidden Attr Link",
        "Hidden Attr Button",
        "CANARY_OPACITY_ZERO",
        "Hidden Opacity Button",
        "CANARY_VIS_HIDDEN_PARENT",
        "CANARY_VIS_HIDDEN_SIBLING",
        "Collapsed Mega Menu Item 1",
        "Collapsed Mega Menu Item 40",
    ),
    expected_headings=(
        "WebR Technical Architecture Overview",
        "1. Dual-Tier Execution Architecture",
        "2. Semantic Folding & APIR Projection",
        "3. Governance, SSRF Pinning & Isolation",
        "4. Differential Oracle & Binary Size Gates",
    ),
)

FIXTURE_2_MANIFEST = FixtureManifest(
    fixture_id="fixture2_complex_form",
    path="/complex-form",
    title="Workspace Provisioning Form",
    raw_html=FIXTURE_2_FORM_HTML,
    expected_interactive=(
        ExpectedControl("textbox", "Full Name"),
        ExpectedControl("textbox", "Work Email"),
        ExpectedControl("password", "Account Password"),
        ExpectedControl("combobox", "Subscription Tier"),
        ExpectedControl("radio", "Monthly Billing"),
        ExpectedControl("radio", "Annual Billing"),
        ExpectedControl("checkbox", "Accept Terms"),
        ExpectedControl("checkbox", "Weekly Digest"),
        ExpectedControl("textbox", "Deployment Notes"),
        ExpectedControl("button", "Create Workspace"),
    ),
    forbidden_hidden=(
        "CANARY_FORM_HIDDEN_TEXT",
        "Hidden Form Helper Button",
        "tok_m4_oracle_9c3e1a",
    ),
    expected_headings=("Create Agent Workspace",),
)

FIXTURE_2_EXPECTED_FORM_FIELDS: List[Tuple[str, str]] = [
    ("_csrf", "tok_m4_oracle_9c3e1a"),
    ("full_name", "Ada Lovelace"),
    ("email", "ada@analytical.test"),
    ("password", "P@ssw0rd!2026"),
    ("tier", "enterprise"),
    ("billing", "annual"),
    ("accept_terms", "yes"),
    ("notes", "Region eu-west & zero-egress"),
    ("submit_action", "create_workspace"),
]

FIXTURE_3_MANIFEST = FixtureManifest(
    fixture_id="fixture3_dynamic_spa",
    path="/spa",
    title="Dynamic Task SPA",
    raw_html=FIXTURE_3_SPA_HTML,
    expected_interactive=(
        ExpectedControl("textbox", "New task title"),
        ExpectedControl("button", "Add Task"),
        ExpectedControl("button", "Refresh Summary"),
        ExpectedControl("checkbox", "Complete Audit APIR"),
        ExpectedControl("button", "Delete Audit APIR"),
        ExpectedControl("checkbox", "Complete Verify Forms"),
        ExpectedControl("button", "Delete Verify Forms"),
    ),
    forbidden_hidden=(
        "CANARY_SPA_HIDDEN_TEXT",
        "Hidden SPA Admin Button",
    ),
    expected_headings=("Interactive Task Board",),
)


# ============================================================================
# Local Deterministic Multi-Page HTTP/1.1 Fixture Server
# ============================================================================


@dataclass
class RecordedSubmission:
    content_type: str
    raw_body: str
    parsed_pairs: List[Tuple[str, str]]


class OracleFixtureServer:
    """In-process deterministic HTTP/1.1 server bound to 127.0.0.1:0."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.submissions: List[RecordedSubmission] = []
        self.css_hits: int = 0
        self._server: Optional[ThreadingHTTPServer] = None
        self._thread: Optional[threading.Thread] = None
        self.port: int = 0

    def start(self) -> None:
        owner = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
                return

            def _send(
                self,
                status: int,
                body: bytes,
                content_type: str,
                extra_headers: Optional[Dict[str, str]] = None,
            ) -> None:
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                if extra_headers:
                    for k, v in extra_headers.items():
                        self.send_header(k, v)
                self.end_headers()
                if body:
                    self.wfile.write(body)

            def do_GET(self) -> None:  # noqa: N802
                parsed = urllib.parse.urlsplit(self.path)
                route = parsed.path

                if route == "/styles/article.css":
                    with owner._lock:
                        owner.css_hits += 1
                    self._send(200, ARTICLE_CSS.encode("utf-8"), "text/css; charset=utf-8")
                elif route == "/article":
                    self._send(200, FIXTURE_1_HTML.encode("utf-8"), "text/html; charset=utf-8")
                elif route == "/complex-form":
                    self._send(200, FIXTURE_2_FORM_HTML.encode("utf-8"), "text/html; charset=utf-8")
                elif route == "/spa":
                    self._send(200, FIXTURE_3_SPA_HTML.encode("utf-8"), "text/html; charset=utf-8")
                elif route == "/form/result":
                    cookie = self.headers.get("Cookie", "")
                    if "oracle_sid=ok_42" not in cookie:
                        self._send(
                            401,
                            b"<!doctype html><html><body><h1>Unauthorized</h1></body></html>",
                            "text/html; charset=utf-8",
                        )
                        return
                    with owner._lock:
                        last = owner.submissions[-1] if owner.submissions else None
                    fields = dict(last.parsed_pairs) if last else {}
                    html = (
                        "<!doctype html><html lang='en'><head><title>Workspace Created</title></head>"
                        "<body><main><h1>Workspace Created</h1>"
                        f"<p>Owner: {fields.get('full_name', '')}</p>"
                        f"<p>Tier: {fields.get('tier', '')}</p>"
                        f"<p>Billing: {fields.get('billing', '')}</p>"
                        "</main></body></html>"
                    )
                    self._send(200, html.encode("utf-8"), "text/html; charset=utf-8")
                else:
                    self._send(
                        404,
                        b"<!doctype html><html><body><h1>404 Not Found</h1></body></html>",
                        "text/html; charset=utf-8",
                    )

            def do_POST(self) -> None:  # noqa: N802
                parsed = urllib.parse.urlsplit(self.path)
                if parsed.path != "/form/submit":
                    self._send(404, b"Not Found", "text/plain; charset=utf-8")
                    return

                cl_raw = self.headers.get("Content-Length", "0")
                cl = int(cl_raw) if cl_raw.isdigit() else 0
                raw_bytes = self.rfile.read(cl) if cl > 0 else b""
                raw_body = raw_bytes.decode("utf-8", errors="replace")
                ct = self.headers.get("Content-Type", "")
                pairs = urllib.parse.parse_qsl(raw_body, keep_blank_values=True)

                with owner._lock:
                    owner.submissions.append(
                        RecordedSubmission(
                            content_type=ct,
                            raw_body=raw_body,
                            parsed_pairs=pairs,
                        )
                    )

                self._send(
                    302,
                    b"",
                    "text/plain; charset=utf-8",
                    extra_headers={
                        "Location": "/form/result",
                        "Set-Cookie": "oracle_sid=ok_42; HttpOnly; Path=/",
                    },
                )

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.port = int(self._server.server_address[1])
        self._thread = threading.Thread(
            target=self._server.serve_forever,
            name="webr-diff-oracle-http",
            daemon=True,
        )
        self._thread.start()

    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def pop_last_submission(self) -> Optional[RecordedSubmission]:
        with self._lock:
            return self.submissions[-1] if self.submissions else None

    def clear_submissions(self) -> None:
        with self._lock:
            self.submissions.clear()

    def stop(self) -> None:
        if self._server is not None:
            self._server.shutdown()
            self._server.server_close()
            self._server = None
        if self._thread is not None:
            self._thread.join(timeout=2.0)
            self._thread = None


# ============================================================================
# Zero-Dependency Headless Chromium CDP Client (RFC 6455 WebSocket)
# ============================================================================


class _MinimalWebSocket:
    """Tiny RFC 6455 client for local Chrome DevTools Protocol JSON-RPC."""

    def __init__(self, ws_url: str, timeout: float = 10.0) -> None:
        parsed = urllib.parse.urlsplit(ws_url)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 80
        path = parsed.path or "/"
        if parsed.query:
            path = f"{path}?{parsed.query}"

        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(timeout)
        self._buf = bytearray()

        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self._sock.sendall(req.encode("ascii"))

        while b"\r\n\r\n" not in self._buf:
            chunk = self._sock.recv(4096)
            if not chunk:
                raise ConnectionError("CDP WebSocket handshake closed unexpectedly")
            self._buf.extend(chunk)

        hdr_end = self._buf.index(b"\r\n\r\n")
        header_block = bytes(self._buf[:hdr_end]).decode("latin-1")
        del self._buf[: hdr_end + 4]

        first_line = header_block.split("\r\n", 1)[0]
        if "101" not in first_line:
            raise ConnectionError(f"CDP WebSocket upgrade failed: {first_line}")

        expected_accept = base64.b64encode(
            hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
        ).decode("ascii")
        if expected_accept not in header_block:
            raise ConnectionError("CDP WebSocket Sec-WebSocket-Accept mismatch")

    def _read_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self._sock.recv(max(4096, n - len(self._buf)))
            if not chunk:
                raise ConnectionError("CDP WebSocket closed while reading frame")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def send_text(self, text: str) -> None:
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        length = len(payload)
        header = bytearray([0x81])
        if length < 126:
            header.append(0x80 | length)
        elif length < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", length))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self._sock.sendall(bytes(header) + masked)

    def _send_pong(self, payload: bytes) -> None:
        mask = os.urandom(4)
        length = len(payload)
        header = bytearray([0x8A, 0x80 | min(length, 125)])
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload[:125]))
        self._sock.sendall(bytes(header) + masked)

    def recv_text(self) -> str:
        fragments: List[bytes] = []
        while True:
            b1, b2 = self._read_exact(2)
            fin = (b1 & 0x80) != 0
            opcode = b1 & 0x0F
            masked = (b2 & 0x80) != 0
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read_exact(8))[0]
            mask_key = self._read_exact(4) if masked else b""
            data = self._read_exact(length)
            if masked:
                data = bytes(b ^ mask_key[i & 3] for i, b in enumerate(data))

            if opcode == 0x9:  # ping
                self._send_pong(data)
                continue
            if opcode == 0xA:  # pong
                continue
            if opcode == 0x8:  # close
                raise ConnectionError("CDP WebSocket closed by browser")
            fragments.append(data)
            if fin:
                return b"".join(fragments).decode("utf-8", errors="replace")

    def close(self) -> None:
        try:
            self._sock.close()
        except OSError:
            pass


class HeadlessChromiumCDP:
    """Manages a Headless Chromium process and CDP ``Accessibility.getFullAXTree``."""

    def __init__(self, binary: str) -> None:
        self.binary = binary
        self._proc: Optional[subprocess.Popen[bytes]] = None
        self._user_dir: Optional[str] = None
        self._ws: Optional[_MinimalWebSocket] = None
        self._next_id = 1
        self.debug_port: int = 0

    @staticmethod
    def discover(explicit_path: Optional[str] = None) -> Optional[str]:
        if explicit_path:
            p = Path(explicit_path)
            if p.is_file():
                return str(p)
            found = shutil.which(explicit_path)
            return found
        for name in ("chromium", "google-chrome", "chromium-browser"):
            found = shutil.which(name)
            if found:
                return found
        return None

    def start(self) -> None:
        self._user_dir = tempfile.mkdtemp(prefix="webr-cdp-")
        # Pick an ephemeral free port for --remote-debugging-port
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            self.debug_port = int(s.getsockname()[1])

        cmd = [
            self.binary,
            "--headless=new",
            "--disable-gpu",
            "--no-sandbox",
            "--disable-dev-shm-usage",
            "--disable-extensions",
            "--no-first-run",
            f"--remote-debugging-port={self.debug_port}",
            f"--user-data-dir={self._user_dir}",
            "about:blank",
        ]
        self._proc = subprocess.Popen(
            cmd,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        # Wait until /json/list responds with a page target
        ws_url: Optional[str] = None
        deadline = time.monotonic() + 12.0
        while time.monotonic() < deadline:
            if self._proc.poll() is not None:
                raise RuntimeError(f"Chromium exited early with code {self._proc.returncode}")
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{self.debug_port}/json/list", timeout=1.0
                ) as resp:
                    targets = json.loads(resp.read().decode("utf-8"))
                for t in targets:
                    if t.get("type") == "page" and t.get("webSocketDebuggerUrl"):
                        ws_url = t["webSocketDebuggerUrl"]
                        break
                if ws_url:
                    break
            except Exception:
                time.sleep(0.1)

        if not ws_url:
            raise TimeoutError("Timed out waiting for Headless Chromium CDP endpoint")

        self._ws = _MinimalWebSocket(ws_url, timeout=15.0)
        self.call("Page.enable")
        self.call("Runtime.enable")
        self.call("Accessibility.enable")

    def call(self, method: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        assert self._ws is not None
        req_id = self._next_id
        self._next_id += 1
        payload: Dict[str, Any] = {"id": req_id, "method": method}
        if params:
            payload["params"] = params
        self._ws.send_text(json.dumps(payload))
        while True:
            msg = json.loads(self._ws.recv_text())
            if msg.get("id") == req_id:
                if "error" in msg:
                    raise RuntimeError(f"CDP {method} error: {msg['error']}")
                return msg.get("result", {})

    def navigate_and_get_axtree(self, url: str, settle_s: float = 0.2) -> Tuple[List[Dict[str, Any]], float]:
        assert self._ws is not None
        t0 = time.perf_counter()
        self.call("Page.navigate", {"url": url})
        # Wait for Page.loadEventFired event
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            raw = self._ws.recv_text()
            msg = json.loads(raw)
            if msg.get("method") == "Page.loadEventFired":
                break
        if settle_s > 0:
            time.sleep(settle_s)
        res = self.call("Accessibility.getFullAXTree")
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        return res.get("nodes", []), elapsed_ms

    def eval_js(self, expr: str) -> Any:
        res = self.call("Runtime.evaluate", {"expression": expr, "returnByValue": True})
        return res.get("result", {}).get("value")

    def rss_mb(self) -> Optional[float]:
        if self._proc is None:
            return None
        return _read_pid_rss_mb(self._proc.pid)

    def stop(self) -> None:
        if self._ws is not None:
            self._ws.close()
            self._ws = None
        if self._proc is not None:
            try:
                self._proc.terminate()
                self._proc.wait(timeout=3.0)
            except Exception:
                try:
                    self._proc.kill()
                except Exception:
                    pass
            self._proc = None
        if self._user_dir is not None:
            shutil.rmtree(self._user_dir, ignore_errors=True)
            self._user_dir = None


# ============================================================================
# Normalization, Tokenization, RSS & Differential Comparison Helpers
# ============================================================================

_WS_RE = re.compile(r"\s+")
_TOKEN_RE = re.compile(r"[A-Za-z0-9_]+|[^\sA-Za-z0-9_]")


def _norm(s: str) -> str:
    return _WS_RE.sub(" ", s).strip()


def _estimate_tokens(text: str) -> int:
    """Deterministic subword-like token estimate (words + punctuation)."""
    return max(1, len(_TOKEN_RE.findall(text)))


def _read_pid_rss_mb(pid: int) -> Optional[float]:
    status_path = Path(f"/proc/{pid}/status")
    if status_path.is_file():
        try:
            for line in status_path.read_text(encoding="utf-8", errors="ignore").splitlines():
                if line.startswith("VmRSS:"):
                    parts = line.split()
                    if len(parts) >= 2 and parts[1].isdigit():
                        return int(parts[1]) / 1024.0
        except OSError:
            pass
    return None


def _read_self_rss_mb() -> Tuple[float, float]:
    """Return (current_rss_mb, peak_rss_mb)."""
    cur = _read_pid_rss_mb(os.getpid())
    peak_kb = float(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss)
    # Linux ru_maxrss is in KiB; macOS is bytes.
    peak_mb = peak_kb / (1024.0 * 1024.0) if sys.platform == "darwin" else peak_kb / 1024.0
    cur_mb = cur if cur is not None else peak_mb
    return (cur_mb, max(cur_mb, peak_mb))


def _extract_apir_interactive(snap: Dict[str, Any]) -> List[ExpectedControl]:
    out: List[ExpectedControl] = []
    for node in snap.get("nodes", []):
        role = str(node.get("role", "")).lower()
        if role in INTERACTIVE_ROLES or node.get("actions"):
            name = _norm(str(node.get("name") or node.get("text") or ""))
            out.append(ExpectedControl(role=role, name=name))
    return out


def _extract_apir_headings(snap: Dict[str, Any]) -> List[str]:
    out: List[str] = []
    for node in snap.get("nodes", []):
        if str(node.get("role", "")).lower() == "heading":
            name = _norm(str(node.get("name") or node.get("text") or ""))
            if name:
                out.append(name)
    return out


def _normalize_cdp_role(raw_role: str) -> str:
    r = raw_role.lower()
    mapping = {
        "link": "link",
        "button": "button",
        "textbox": "textbox",
        "searchbox": "searchbox",
        "checkbox": "checkbox",
        "radio": "radio",
        "combobox": "combobox",
        "menulist": "combobox",
        "listbox": "combobox",
        "tab": "tab",
        "menuitem": "menuitem",
    }
    return mapping.get(r, r)


def _extract_cdp_interactive(ax_nodes: Sequence[Dict[str, Any]]) -> List[ExpectedControl]:
    out: List[ExpectedControl] = []
    for n in ax_nodes:
        if n.get("ignored"):
            continue
        role_raw = str((n.get("role") or {}).get("value") or "")
        role = _normalize_cdp_role(role_raw)
        if role not in INTERACTIVE_ROLES:
            continue
        name = _norm(str((n.get("name") or {}).get("value") or ""))
        if not name:
            continue
        out.append(ExpectedControl(role=role, name=name))
    return out


def _roles_compatible(expected_role: str, actual_role: str) -> bool:
    if expected_role == actual_role:
        return True
    # Chromium AXTree reports <input type="password"> as role="textbox"
    if {expected_role, actual_role} == {"password", "textbox"}:
        return True
    return False


def _compare_interactive_sets(
    expected: Sequence[ExpectedControl],
    actual: Sequence[ExpectedControl],
) -> Tuple[int, int, int, List[str]]:
    """Return (matched_count, total_expected, exact_accname_matches, missing_descriptions)."""
    matched = 0
    accname_matches = 0
    missing: List[str] = []
    for exp in expected:
        exp_name = _norm(exp.name)
        hit = False
        exact = False
        for act in actual:
            if not _roles_compatible(exp.role, act.role):
                continue
            act_name = _norm(act.name)
            if act_name == exp_name:
                hit = True
                exact = True
                break
            if exp_name and (exp_name.lower() == act_name.lower() or exp_name in act_name):
                hit = True
        if hit:
            matched += 1
            if exact:
                accname_matches += 1
        else:
            missing.append(f"{exp.role}:{exp.name!r}")
    return matched, len(expected), accname_matches, missing


def _check_hidden_leaks(snap_raw: str, forbidden: Sequence[str]) -> Tuple[int, int, List[str]]:
    leaked = [marker for marker in forbidden if marker in snap_raw]
    return len(leaked), len(forbidden), leaked


# ============================================================================
# Per-Fixture Evaluation Results
# ============================================================================


@dataclass
class FixtureResult:
    fixture_id: str
    url: str
    raw_html_bytes: int
    apir_json_bytes: int
    raw_html_tokens: int
    apir_json_tokens: int
    interactive_matched: int
    interactive_total: int
    accname_exact: int
    missing_controls: List[str]
    hidden_leaked: int
    hidden_total: int
    leaked_markers: List[str]
    headings_matched: int
    headings_total: int
    latency_median_ms: float
    latency_p95_ms: float
    apir_node_count: int
    tier: int
    extra_checks: Dict[str, Any] = field(default_factory=dict)
    chromium_comparison: Optional[Dict[str, Any]] = None

    @property
    def interactive_recall_pct(self) -> float:
        return (self.interactive_matched / self.interactive_total * 100.0) if self.interactive_total else 100.0

    @property
    def hidden_fp_rate_pct(self) -> float:
        return (self.hidden_leaked / self.hidden_total * 100.0) if self.hidden_total else 0.0

    @property
    def byte_compression_ratio(self) -> float:
        return self.raw_html_bytes / max(1, self.apir_json_bytes)

    @property
    def token_compression_ratio(self) -> float:
        return self.raw_html_tokens / max(1, self.apir_json_tokens)


# ============================================================================
# Oracle Runner
# ============================================================================


def _measure_navigate_snapshot(
    page: webr.Page,
    url: str,
    *,
    iterations: int,
    tier_policy: webr.WebrTierPolicy = webr.WebrTierPolicy.AUTO,
    load_stylesheets: bool = True,
) -> Tuple[str, float, float]:
    """Run one warm-up plus *iterations* measured navigate+snapshot cycles."""
    page.navigate(url, tier_policy=tier_policy, load_stylesheets=load_stylesheets)
    _ = page.snapshot_json()

    samples_ms: List[float] = []
    last_raw = ""
    for _ in range(max(1, iterations)):
        t0 = time.perf_counter()
        page.navigate(url, tier_policy=tier_policy, load_stylesheets=load_stylesheets)
        last_raw = page.snapshot_json()
        samples_ms.append((time.perf_counter() - t0) * 1000.0)

    samples_ms.sort()
    median_ms = statistics.median(samples_ms)
    p95_idx = min(len(samples_ms) - 1, max(0, int(round(0.95 * (len(samples_ms) - 1)))))
    p95_ms = samples_ms[p95_idx]
    return last_raw, median_ms, p95_ms


def _evaluate_fixture_1_article(
    session: webr.Session,
    server: OracleFixtureServer,
    iterations: int,
    cdp: Optional[HeadlessChromiumCDP],
) -> FixtureResult:
    url = server.base_url() + FIXTURE_1_MANIFEST.path
    with session.new_page() as page:
        snap_raw, med_ms, p95_ms = _measure_navigate_snapshot(
            page,
            url,
            iterations=iterations,
            tier_policy=webr.WebrTierPolicy.AUTO,
            load_stylesheets=True,
        )

    snap = json.loads(snap_raw)
    actual_interactive = _extract_apir_interactive(snap)
    matched, total, acc_exact, missing = _compare_interactive_sets(
        FIXTURE_1_MANIFEST.expected_interactive, actual_interactive
    )
    leaked_cnt, hidden_total, leaked_list = _check_hidden_leaks(
        snap_raw, FIXTURE_1_MANIFEST.forbidden_hidden
    )
    actual_headings = _extract_apir_headings(snap)
    headings_matched = sum(1 for h in FIXTURE_1_MANIFEST.expected_headings if h in actual_headings)

    extra: Dict[str, Any] = {
        "external_css_loaded": server.css_hits >= 1,
        "visibility_child_recovered": (
            "Recovered Visible Action" in snap_raw and "Recovered Appendix Link" in snap_raw
        ),
        "structured_data_jsonld": "TechArticle" in snap_raw,
        "tier0_zero_js": snap.get("page", {}).get("tier") == 0,
    }

    cdp_cmp: Optional[Dict[str, Any]] = None
    if cdp is not None:
        ax_nodes, chr_ms = cdp.navigate_and_get_axtree(url)
        chr_interactive = _extract_cdp_interactive(ax_nodes)
        c_matched, c_total, c_acc, c_missing = _compare_interactive_sets(
            chr_interactive, actual_interactive
        )
        cdp_cmp = {
            "chromium_interactive_count": len(chr_interactive),
            "webr_vs_chromium_recall_pct": (c_matched / c_total * 100.0) if c_total else 100.0,
            "webr_vs_chromium_accname_pct": (c_acc / c_total * 100.0) if c_total else 100.0,
            "chromium_latency_ms": round(chr_ms, 2),
            "missing_vs_chromium": c_missing,
        }

    return FixtureResult(
        fixture_id=FIXTURE_1_MANIFEST.fixture_id,
        url=url,
        raw_html_bytes=len(FIXTURE_1_HTML.encode("utf-8")),
        apir_json_bytes=len(snap_raw.encode("utf-8")),
        raw_html_tokens=_estimate_tokens(FIXTURE_1_HTML),
        apir_json_tokens=_estimate_tokens(snap_raw),
        interactive_matched=matched,
        interactive_total=total,
        accname_exact=acc_exact,
        missing_controls=missing,
        hidden_leaked=leaked_cnt,
        hidden_total=hidden_total,
        leaked_markers=leaked_list,
        headings_matched=headings_matched,
        headings_total=len(FIXTURE_1_MANIFEST.expected_headings),
        latency_median_ms=med_ms,
        latency_p95_ms=p95_ms,
        apir_node_count=len(snap.get("nodes", [])),
        tier=int(snap.get("page", {}).get("tier", 0)),
        extra_checks=extra,
        chromium_comparison=cdp_cmp,
    )


def _evaluate_fixture_2_complex_form(
    session: webr.Session,
    server: OracleFixtureServer,
    iterations: int,
    cdp: Optional[HeadlessChromiumCDP],
) -> Tuple[FixtureResult, bool, Dict[str, Any]]:
    url = server.base_url() + FIXTURE_2_MANIFEST.path
    server.clear_submissions()

    with session.new_page() as page:
        snap_raw, med_ms, p95_ms = _measure_navigate_snapshot(
            page,
            url,
            iterations=iterations,
            tier_policy=webr.WebrTierPolicy.AUTO,
            load_stylesheets=True,
        )
        snap = json.loads(snap_raw)

        # Verify APIR security guarantees BEFORE submitting
        forms = snap.get("forms", [])
        csrf_field_present = False
        if forms:
            for fld in forms[0].get("fields", []):
                if fld.get("name") == "_csrf" and fld.get("present") is True:
                    csrf_field_present = True
        csrf_not_leaked = "tok_m4_oracle_9c3e1a" not in snap_raw
        password_masked_initial = '"masked":true' in snap_raw

        # Execute complex form interactions
        actions = [
            {"op": "fill", "locator": {"role": "textbox", "name": "Full Name"}, "value": "Ada Lovelace"},
            {"op": "fill", "locator": {"role": "textbox", "name": "Work Email"}, "value": "ada@analytical.test"},
            {"op": "fill", "locator": {"role": "password", "name": "Account Password"}, "value": "P@ssw0rd!2026"},
            {"op": "select", "locator": {"role": "combobox", "name": "Subscription Tier"}, "value": "enterprise"},
            {"op": "check", "locator": {"role": "radio", "name": "Annual Billing"}},
            {"op": "check", "locator": {"role": "checkbox", "name": "Accept Terms"}},
            {
                "op": "fill",
                "locator": {"role": "textbox", "name": "Deployment Notes"},
                "value": "Region eu-west & zero-egress",
            },
        ]
        for act in actions:
            res = page.act(act)
            assert res.get("ok") is True, f"Form action failed: {act} -> {res}"

        # Snapshot after filling password: plaintext password must NEVER leak!
        post_fill_snap = page.snapshot_json()
        password_not_leaked_after_fill = "P@ssw0rd!2026" not in post_fill_snap

        # Submit form and follow 302 redirect with HttpOnly cookie
        sub_res = page.act({"op": "click", "locator": {"role": "button", "name": "Create Workspace"}})
        result_snap_raw = page.snapshot_json()

    webr_sub = server.pop_last_submission()
    expected_urlencoded = urllib.parse.urlencode(FIXTURE_2_EXPECTED_FORM_FIELDS)

    webr_pairs_ok = (
        webr_sub is not None
        and "application/x-www-form-urlencoded" in webr_sub.content_type
        and webr_sub.parsed_pairs == FIXTURE_2_EXPECTED_FORM_FIELDS
        and webr_sub.raw_body == expected_urlencoded
    )
    redirect_authed_ok = (
        sub_res.get("navigated") is True
        and "Workspace Created" in result_snap_raw
        and "Owner: Ada Lovelace" in result_snap_raw
        and "Tier: enterprise" in result_snap_raw
        and "Billing: annual" in result_snap_raw
    )

    actual_interactive = _extract_apir_interactive(snap)
    matched, total, acc_exact, missing = _compare_interactive_sets(
        FIXTURE_2_MANIFEST.expected_interactive, actual_interactive
    )
    leaked_cnt, hidden_total, leaked_list = _check_hidden_leaks(
        snap_raw, FIXTURE_2_MANIFEST.forbidden_hidden
    )
    if not password_not_leaked_after_fill:
        leaked_cnt += 1
        leaked_list.append("P@ssw0rd!2026")
    hidden_total += 1  # include filled password secrecy check

    actual_headings = _extract_apir_headings(snap)
    headings_matched = sum(1 for h in FIXTURE_2_MANIFEST.expected_headings if h in actual_headings)

    cdp_cmp: Optional[Dict[str, Any]] = None
    chromium_payload_parity = True
    if cdp is not None:
        ax_nodes, chr_ms = cdp.navigate_and_get_axtree(url)
        chr_interactive = _extract_cdp_interactive(ax_nodes)
        c_matched, c_total, c_acc, c_missing = _compare_interactive_sets(
            chr_interactive, actual_interactive
        )
        # Drive identical form submission in Chromium and compare raw HTTP POST payloads!
        server.clear_submissions()
        cdp.eval_js(
            """
            (function() {
              document.getElementById('f-name').value = 'Ada Lovelace';
              document.getElementById('f-email').value = 'ada@analytical.test';
              document.getElementById('f-pass').value = 'P@ssw0rd!2026';
              document.getElementById('f-tier').value = 'enterprise';
              document.getElementById('r-annual').checked = true;
              document.getElementById('f-terms').checked = true;
              document.getElementById('f-notes').value = 'Region eu-west & zero-egress';
              document.getElementById('submit-btn').click();
              return true;
            })();
            """
        )
        time.sleep(0.35)
        chr_sub = server.pop_last_submission()
        chromium_payload_parity = (
            chr_sub is not None
            and webr_sub is not None
            and chr_sub.parsed_pairs == webr_sub.parsed_pairs
            and chr_sub.raw_body == webr_sub.raw_body
        )
        cdp_cmp = {
            "chromium_interactive_count": len(chr_interactive),
            "webr_vs_chromium_recall_pct": (c_matched / c_total * 100.0) if c_total else 100.0,
            "webr_vs_chromium_accname_pct": (c_acc / c_total * 100.0) if c_total else 100.0,
            "chromium_latency_ms": round(chr_ms, 2),
            "chromium_form_payload_exact_match": chromium_payload_parity,
            "missing_vs_chromium": c_missing,
        }

    form_equiv_ok = (
        webr_pairs_ok
        and redirect_authed_ok
        and csrf_field_present
        and csrf_not_leaked
        and password_masked_initial
        and password_not_leaked_after_fill
        and chromium_payload_parity
    )
    form_detail = {
        "csrf_present_metadata": csrf_field_present,
        "csrf_value_redacted": csrf_not_leaked,
        "password_masked_in_apir": password_masked_initial,
        "password_not_leaked_after_fill": password_not_leaked_after_fill,
        "payload_matches_ground_truth": webr_pairs_ok,
        "redirect_and_httponly_cookie_ok": redirect_authed_ok,
        "chromium_payload_parity": chromium_payload_parity if cdp is not None else "n/a",
        "captured_body": webr_sub.raw_body if webr_sub else "",
        "expected_body": expected_urlencoded,
    }

    res = FixtureResult(
        fixture_id=FIXTURE_2_MANIFEST.fixture_id,
        url=url,
        raw_html_bytes=len(FIXTURE_2_FORM_HTML.encode("utf-8")),
        apir_json_bytes=len(snap_raw.encode("utf-8")),
        raw_html_tokens=_estimate_tokens(FIXTURE_2_FORM_HTML),
        apir_json_tokens=_estimate_tokens(snap_raw),
        interactive_matched=matched,
        interactive_total=total,
        accname_exact=acc_exact,
        missing_controls=missing,
        hidden_leaked=leaked_cnt,
        hidden_total=hidden_total,
        leaked_markers=leaked_list,
        headings_matched=headings_matched,
        headings_total=len(FIXTURE_2_MANIFEST.expected_headings),
        latency_median_ms=med_ms,
        latency_p95_ms=p95_ms,
        apir_node_count=len(snap.get("nodes", [])),
        tier=int(snap.get("page", {}).get("tier", 0)),
        extra_checks=form_detail,
        chromium_comparison=cdp_cmp,
    )
    return res, form_equiv_ok, form_detail


def _evaluate_fixture_3_spa(
    session: webr.Session,
    server: OracleFixtureServer,
    iterations: int,
    cdp: Optional[HeadlessChromiumCDP],
) -> FixtureResult:
    url = server.base_url() + FIXTURE_3_MANIFEST.path
    with session.new_page() as page:
        snap_raw, med_ms, p95_ms = _measure_navigate_snapshot(
            page,
            url,
            iterations=iterations,
            tier_policy=webr.WebrTierPolicy.AUTO,
            load_stylesheets=True,
        )
        snap0 = json.loads(snap_raw)

        # Verify empty-shell auto-promotion to Tier 1
        auto_promoted = int(snap0.get("page", {}).get("tier", 0)) == 1
        initial_status_ok = "Tasks: 2 total, 0 completed" in snap_raw

        # Dynamic SPA mutations via fill + click + check + click(delete)
        r_fill = page.act(
            {"op": "fill", "locator": {"role": "textbox", "name": "New task title"}, "value": "Ship M4 Oracle"}
        )
        r_add = page.act({"op": "click", "locator": {"role": "button", "name": "Add Task"}})
        snap_after_add_raw = page.snapshot_json()
        snap_after_add = json.loads(snap_after_add_raw)

        add_ok = (
            r_fill.get("ok") is True
            and r_add.get("ok") is True
            and "Ship M4 Oracle" in snap_after_add_raw
            and "Tasks: 3 total, 0 completed" in snap_after_add_raw
        )

        # Check newly added task checkbox
        r_chk = page.act(
            {"op": "check", "locator": {"role": "checkbox", "name": "Complete Ship M4 Oracle"}}
        )
        snap_after_chk_raw = page.snapshot_json()
        snap_after_chk = json.loads(snap_after_chk_raw)
        chk_state_ok = False
        for node in snap_after_chk.get("nodes", []):
            if (
                node.get("role") == "checkbox"
                and node.get("name") == "Complete Ship M4 Oracle"
                and "checked" in (node.get("states") or [])
            ):
                chk_state_ok = True
                break
        check_ok = r_chk.get("ok") is True and chk_state_ok

        # Delete first initial task ("Audit APIR")
        r_del = page.act({"op": "click", "locator": {"role": "button", "name": "Delete Audit APIR"}})
        snap_after_del_raw = page.snapshot_json()
        delete_ok = (
            r_del.get("ok") is True
            and "Delete Audit APIR" not in snap_after_del_raw
            and "Ship M4 Oracle" in snap_after_del_raw
        )

    # Compare both initial hydrated controls AND post-add dynamically created controls
    actual_initial = _extract_apir_interactive(snap0)
    m0, t0, a0, miss0 = _compare_interactive_sets(FIXTURE_3_MANIFEST.expected_interactive, actual_initial)

    expected_post_add = (
        ExpectedControl("checkbox", "Complete Ship M4 Oracle"),
        ExpectedControl("button", "Delete Ship M4 Oracle"),
    )
    actual_post_add = _extract_apir_interactive(snap_after_add)
    m1, t1, a1, miss1 = _compare_interactive_sets(expected_post_add, actual_post_add)

    leaked_cnt, hidden_total, leaked_list = _check_hidden_leaks(
        snap_raw + "\n" + snap_after_add_raw + "\n" + snap_after_del_raw,
        FIXTURE_3_MANIFEST.forbidden_hidden,
    )
    actual_headings = _extract_apir_headings(snap0)
    headings_matched = sum(1 for h in FIXTURE_3_MANIFEST.expected_headings if h in actual_headings)

    cdp_cmp: Optional[Dict[str, Any]] = None
    if cdp is not None:
        ax_nodes, chr_ms = cdp.navigate_and_get_axtree(url, settle_s=0.25)
        chr_interactive = _extract_cdp_interactive(ax_nodes)
        c_matched, c_total, c_acc, c_missing = _compare_interactive_sets(
            chr_interactive, actual_initial
        )
        cdp_cmp = {
            "chromium_interactive_count": len(chr_interactive),
            "webr_vs_chromium_recall_pct": (c_matched / c_total * 100.0) if c_total else 100.0,
            "webr_vs_chromium_accname_pct": (c_acc / c_total * 100.0) if c_total else 100.0,
            "chromium_latency_ms": round(chr_ms, 2),
            "missing_vs_chromium": c_missing,
        }

    return FixtureResult(
        fixture_id=FIXTURE_3_MANIFEST.fixture_id,
        url=url,
        raw_html_bytes=len(FIXTURE_3_SPA_HTML.encode("utf-8")),
        apir_json_bytes=len(snap_raw.encode("utf-8")),
        raw_html_tokens=_estimate_tokens(FIXTURE_3_SPA_HTML),
        apir_json_tokens=_estimate_tokens(snap_raw),
        interactive_matched=m0 + m1,
        interactive_total=t0 + t1,
        accname_exact=a0 + a1,
        missing_controls=miss0 + miss1,
        hidden_leaked=leaked_cnt,
        hidden_total=hidden_total,
        leaked_markers=leaked_list,
        headings_matched=headings_matched,
        headings_total=len(FIXTURE_3_MANIFEST.expected_headings),
        latency_median_ms=med_ms,
        latency_p95_ms=p95_ms,
        apir_node_count=len(snap0.get("nodes", [])),
        tier=int(snap0.get("page", {}).get("tier", 0)),
        extra_checks={
            "empty_shell_auto_promoted_tier1": auto_promoted,
            "initial_status_rendered": initial_status_ok,
            "spa_fill_and_add_ok": add_ok,
            "spa_check_dynamic_item_ok": check_ok,
            "spa_delete_item_ok": delete_ok,
        },
        chromium_comparison=cdp_cmp,
    )


def _print_kpi_report(
    results: Sequence[FixtureResult],
    form_equiv_ok: bool,
    cur_rss_mb: float,
    peak_rss_mb: float,
    chromium_path: Optional[str],
    chromium_rss_mb: Optional[float],
    webr_ver: str,
) -> Tuple[bool, Dict[str, Any]]:
    total_int_matched = sum(r.interactive_matched for r in results)
    total_int_expected = sum(r.interactive_total for r in results)
    total_acc_exact = sum(r.accname_exact for r in results)
    total_hidden_leaked = sum(r.hidden_leaked for r in results)
    total_hidden_checks = sum(r.hidden_total for r in results)
    total_raw_bytes = sum(r.raw_html_bytes for r in results)
    total_apir_bytes = sum(r.apir_json_bytes for r in results)
    total_raw_tokens = sum(r.raw_html_tokens for r in results)
    total_apir_tokens = sum(r.apir_json_tokens for r in results)

    overall_recall = (total_int_matched / total_int_expected * 100.0) if total_int_expected else 100.0
    overall_accname = (total_acc_exact / total_int_expected * 100.0) if total_int_expected else 100.0
    overall_fp = (total_hidden_leaked / total_hidden_checks * 100.0) if total_hidden_checks else 0.0
    form_equiv_pct = 100.0 if form_equiv_ok else 0.0
    overall_byte_ratio = total_raw_bytes / max(1, total_apir_bytes)
    overall_tok_ratio = total_raw_tokens / max(1, total_apir_tokens)

    # SPA mutation gate check
    spa_res = next(r for r in results if r.fixture_id == "fixture3_dynamic_spa")
    spa_mutations_ok = all(bool(v) for v in spa_res.extra_checks.values())

    # Chromium live AXTree recall gate (when active)
    chromium_recall_ok = True
    chromium_recalls = [
        r.chromium_comparison["webr_vs_chromium_recall_pct"]
        for r in results
        if r.chromium_comparison is not None
    ]
    if chromium_recalls:
        chromium_recall_ok = (sum(chromium_recalls) / len(chromium_recalls)) >= MIN_INTERACTIVE_RECALL_PCT

    gates = {
        "interactive_recall": overall_recall >= MIN_INTERACTIVE_RECALL_PCT,
        "hidden_fp_rate": overall_fp <= MAX_HIDDEN_FP_RATE_PCT,
        "form_equivalence": form_equiv_pct >= REQUIRED_FORM_EQUIVALENCE_PCT,
        "spa_dom_mutations": spa_mutations_ok,
        "chromium_cdp_recall": chromium_recall_ok,
    }
    all_passed = all(gates.values())

    mode_label = (
        f"Manifest + Live Headless Chromium CDP ({chromium_path})"
        if chromium_path
        else "Deterministic Ground-Truth Manifest (Chromium binary not found on PATH)"
    )

    print("=" * 88)
    print(f"WebR M4 Differential Testing Oracle Report (libwebr v{webr_ver})")
    print(f"Oracle Mode : {mode_label}")
    print("=" * 88)
    print(
        f"{'Fixture':<24} {'Tier':>4} {'Recall':>9} {'HiddenFP':>9} "
        f"{'Bytes(H->A)':>14} {'ByteX':>6} {'TokX':>6} {'Med/P95 ms':>12}"
    )
    print("-" * 88)
    for r in results:
        bytes_col = f"{r.raw_html_bytes}->{r.apir_json_bytes}"
        lat_col = f"{r.latency_median_ms:.2f}/{r.latency_p95_ms:.2f}"
        print(
            f"{r.fixture_id:<24} {r.tier:>4} "
            f"{r.interactive_recall_pct:>8.1f}% "
            f"{r.hidden_fp_rate_pct:>8.2f}% "
            f"{bytes_col:>14} "
            f"{r.byte_compression_ratio:>5.2f}x "
            f"{r.token_compression_ratio:>5.2f}x "
            f"{lat_col:>12}"
        )
        if r.missing_controls:
            print(f"   [WARN] missing controls: {r.missing_controls}")
        if r.leaked_markers:
            print(f"   [FAIL] leaked hidden markers: {r.leaked_markers}")
        if r.chromium_comparison:
            cc = r.chromium_comparison
            print(
                f"   [CDP] vs Chromium AXTree ({cc['chromium_interactive_count']} controls): "
                f"Recall={cc['webr_vs_chromium_recall_pct']:.1f}%, "
                f"AccName={cc['webr_vs_chromium_accname_pct']:.1f}%, "
                f"ChromiumLat={cc['chromium_latency_ms']:.1f} ms"
            )

    print("-" * 88)
    print("RFC-0005 §3 Aggregate KPI Summary:")
    print(
        f"  Interactive Control Recall      : {overall_recall:6.2f}% "
        f"({total_int_matched}/{total_int_expected})  "
        f"[gate >= {MIN_INTERACTIVE_RECALL_PCT:.1f}%]  {'PASS' if gates['interactive_recall'] else 'FAIL'}"
    )
    print(
        f"  AccName Exact Match Rate        : {overall_accname:6.2f}% "
        f"({total_acc_exact}/{total_int_expected})"
    )
    print(
        f"  Hidden Node False Positive Rate : {overall_fp:6.2f}% "
        f"({total_hidden_leaked}/{total_hidden_checks})  "
        f"[gate <= {MAX_HIDDEN_FP_RATE_PCT:.1f}%]   {'PASS' if gates['hidden_fp_rate'] else 'FAIL'}"
    )
    print(
        f"  Form Submission Equivalence     : {form_equiv_pct:6.2f}% "
        f"[gate == {REQUIRED_FORM_EQUIVALENCE_PCT:.1f}%] {'PASS' if gates['form_equivalence'] else 'FAIL'}"
    )
    print(
        f"  SPA Dynamic Mutation Parity     : {'100.00%' if spa_mutations_ok else '  0.00%'} "
        f"[fill+click+check+delete] {'PASS' if gates['spa_dom_mutations'] else 'FAIL'}"
    )
    art = results[0]
    print(
        f"  SSR Article Compression Ratio   : {art.byte_compression_ratio:.2f}x bytes "
        f"({art.raw_html_bytes} -> {art.apir_json_bytes} B), "
        f"{art.token_compression_ratio:.2f}x tokens ({art.raw_html_tokens} -> {art.apir_json_tokens} tok)"
    )
    print(
        f"  Aggregate Compression Ratio     : {overall_byte_ratio:.2f}x bytes, "
        f"{overall_tok_ratio:.2f}x tokens"
    )
    print(
        f"  Process RSS (Python + libwebr)  : {cur_rss_mb:.2f} MB current / {peak_rss_mb:.2f} MB peak"
    )
    if chromium_rss_mb is not None:
        print(f"  Headless Chromium Process RSS   : {chromium_rss_mb:.2f} MB")
    print("=" * 88)
    print(f"OVERALL ORACLE VERDICT: {'PASS' if all_passed else 'FAIL'}")

    summary = {
        "webr_version": webr_ver,
        "oracle_mode": "cdp+manifest" if chromium_path else "manifest",
        "chromium_binary": chromium_path,
        "overall_passed": all_passed,
        "gates": gates,
        "kpis": {
            "interactive_recall_pct": round(overall_recall, 2),
            "accname_exact_pct": round(overall_accname, 2),
            "hidden_fp_rate_pct": round(overall_fp, 2),
            "form_equivalence_pct": round(form_equiv_pct, 2),
            "ssr_article_byte_compression_ratio": round(art.byte_compression_ratio, 2),
            "ssr_article_token_compression_ratio": round(art.token_compression_ratio, 2),
            "aggregate_byte_compression_ratio": round(overall_byte_ratio, 2),
            "aggregate_token_compression_ratio": round(overall_tok_ratio, 2),
            "process_rss_current_mb": round(cur_rss_mb, 2),
            "process_rss_peak_mb": round(peak_rss_mb, 2),
            "chromium_rss_mb": round(chromium_rss_mb, 2) if chromium_rss_mb is not None else None,
        },
        "fixtures": [
            {
                "fixture_id": r.fixture_id,
                "tier": r.tier,
                "interactive_recall_pct": round(r.interactive_recall_pct, 2),
                "hidden_fp_rate_pct": round(r.hidden_fp_rate_pct, 2),
                "raw_html_bytes": r.raw_html_bytes,
                "apir_json_bytes": r.apir_json_bytes,
                "byte_compression_ratio": round(r.byte_compression_ratio, 2),
                "token_compression_ratio": round(r.token_compression_ratio, 2),
                "latency_median_ms": round(r.latency_median_ms, 2),
                "latency_p95_ms": round(r.latency_p95_ms, 2),
                "apir_node_count": r.apir_node_count,
                "extra_checks": r.extra_checks,
                "chromium_comparison": r.chromium_comparison,
            }
            for r in results
        ],
    }
    return all_passed, summary


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="WebR M4 Differential Testing Oracle (RFC-0005 §3)"
    )
    parser.add_argument(
        "--lib-path",
        default=None,
        help="Explicit path to libwebr.so (defaults to WEBR_LIB_PATH or auto-discovery)",
    )
    parser.add_argument(
        "--chromium",
        default=None,
        help="Path to Chromium/Chrome binary for live CDP Accessibility.getFullAXTree comparison",
    )
    parser.add_argument(
        "--no-chromium",
        action="store_true",
        help="Skip Chromium auto-detection and run ground-truth manifest oracle only",
    )
    parser.add_argument(
        "--iterations",
        type=int,
        default=5,
        help="Warm navigate+snapshot iterations per fixture for latency stats (default: 5)",
    )
    parser.add_argument(
        "--json-report",
        default=None,
        help="Optional path to write JSON KPI report",
    )
    args = parser.parse_args(argv)

    if args.lib_path:
        os.environ["WEBR_LIB_PATH"] = args.lib_path

    webr_ver = webr.version(args.lib_path)

    chromium_path: Optional[str] = None
    cdp: Optional[HeadlessChromiumCDP] = None
    chromium_rss_mb: Optional[float] = None
    if not args.no_chromium:
        chromium_path = HeadlessChromiumCDP.discover(args.chromium)
        if args.chromium and not chromium_path:
            print(f"[ERROR] --chromium binary not found: {args.chromium}", file=sys.stderr)
            return 2

    server = OracleFixtureServer()
    server.start()
    try:
        if chromium_path:
            cdp = HeadlessChromiumCDP(chromium_path)
            try:
                cdp.start()
            except Exception as exc:
                print(
                    f"[WARN] Failed to start Headless Chromium ({chromium_path}): {exc}\n"
                    "       Falling back to deterministic ground-truth manifest oracle.",
                    file=sys.stderr,
                )
                cdp.stop()
                cdp = None
                chromium_path = None

        with webr.Engine(block_private_ips=False, lib_path=args.lib_path) as engine:
            with engine.new_session() as session:
                f1 = _evaluate_fixture_1_article(session, server, args.iterations, cdp)
                f2, form_ok, _form_detail = _evaluate_fixture_2_complex_form(
                    session, server, args.iterations, cdp
                )
                f3 = _evaluate_fixture_3_spa(session, server, args.iterations, cdp)

        if cdp is not None:
            chromium_rss_mb = cdp.rss_mb()

        cur_rss_mb, peak_rss_mb = _read_self_rss_mb()
        passed, summary = _print_kpi_report(
            [f1, f2, f3],
            form_ok,
            cur_rss_mb,
            peak_rss_mb,
            chromium_path,
            chromium_rss_mb,
            webr_ver,
        )

        if args.json_report:
            Path(args.json_report).write_text(
                json.dumps(summary, indent=2, ensure_ascii=False) + "\n",
                encoding="utf-8",
            )

        return 0 if passed else 1
    finally:
        if cdp is not None:
            cdp.stop()
        server.stop()


if __name__ == "__main__":
    raise SystemExit(main())
