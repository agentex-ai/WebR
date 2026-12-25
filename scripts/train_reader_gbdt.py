#!/usr/bin/env python3
"""
RFC-0006 Quantized GBDT Reader Model Trainer & WBRM v1 Binary Serializer.

Pure Python 3 standard library only (zero pip dependencies).
Produces .webrm binary files byte-for-byte compatible with webr_gbdt_load_buffer()
in src/semantic/webr_gbdt.c.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import struct
import sys
from typing import Any, Dict, List, Optional, Sequence, Tuple

WEBR_GBDT_MAGIC = 0x4D524257  # "WBRM" little-endian
WEBR_GBDT_VERSION = 1
WEBR_GBDT_NODE_LEAF = 1 << 0
WEBR_GBDT_MAX_DEPTH = 16
WEBR_READER_FEAT_COUNT = 24

HEADER_FMT = "<IHHHhhH"  # 16 bytes
NODE_FMT = "<BBhHH"      # 8 bytes

FEATURE_NAMES: Tuple[str, ...] = (
    "text_chars",
    "word_count",
    "link_density",
    "punct_density",
    "dom_depth",
    "tag_kind",
    "in_main",
    "in_article",
    "in_chrome",
    "pos_class_score",
    "neg_class_score",
    "is_heading",
    "is_code_or_quote",
    "rel_doc_pos",
    "interactive_cnt",
    "digit_ratio",
    "prev_text_chars",
    "prev_link_density",
    "prev_neg_score",
    "prev_same_parent",
    "next_text_chars",
    "next_link_density",
    "next_neg_score",
    "next_same_parent",
)


def clamp_i16(val: int) -> int:
    if val > 32767:
        return 32767
    if val < -32768:
        return -32768
    return int(val)


def serialize_wbrm(forest: Dict[str, Any]) -> bytes:
    """Serialize forest dict into exact WBRM v1 little-endian binary bytes."""
    num_features = int(forest["num_features"])
    trees: List[List[Dict[str, int]]] = forest["trees"]
    num_trees = len(trees)
    base_score = clamp_i16(int(forest.get("base_score", 0)))
    threshold = clamp_i16(int(forest.get("threshold", 0)))

    if not (1 <= num_features <= 256):
        raise ValueError(f"invalid num_features: {num_features}")
    if not (1 <= num_trees <= 4096):
        raise ValueError(f"invalid num_trees: {num_trees}")

    out = bytearray()
    out += struct.pack(
        HEADER_FMT,
        WEBR_GBDT_MAGIC,
        WEBR_GBDT_VERSION,
        num_features,
        num_trees,
        base_score,
        threshold,
        0,
    )

    for tree in trees:
        if len(tree) == 0 or len(tree) > 65535:
            raise ValueError(f"invalid tree node count: {len(tree)}")
        out += struct.pack("<H", len(tree))

    for tree in trees:
        for node in tree:
            out += struct.pack(
                NODE_FMT,
                int(node["feature_idx"]) & 0xFF,
                int(node["flags"]) & 0xFF,
                clamp_i16(int(node["threshold"])),
                int(node["left_idx"]) & 0xFFFF,
                int(node["right_idx"]) & 0xFFFF,
            )

    return bytes(out)


def _validate_tree(nodes: List[Dict[str, int]], num_features: int) -> None:
    n = len(nodes)
    if n == 0:
        raise ValueError("empty tree")
    for idx, node in enumerate(nodes):
        if node["flags"] & WEBR_GBDT_NODE_LEAF:
            continue
        if node["feature_idx"] >= num_features:
            raise ValueError(f"node {idx}: feature_idx out of range")
        if node["left_idx"] >= n or node["right_idx"] >= n:
            raise ValueError(f"node {idx}: child index out of bounds")
        if node["left_idx"] == idx or node["right_idx"] == idx:
            raise ValueError(f"node {idx}: self-loop")

    state = [0] * n
    height = [0] * n

    def dfs(u: int, depth: int) -> int:
        if state[u] == 1:
            raise ValueError("cycle detected in tree")
        if state[u] == 2:
            if depth + height[u] > WEBR_GBDT_MAX_DEPTH:
                raise ValueError("tree exceeds max depth")
            return height[u]
        if nodes[u]["flags"] & WEBR_GBDT_NODE_LEAF:
            state[u] = 2
            height[u] = 0
            return 0
        if depth >= WEBR_GBDT_MAX_DEPTH:
            raise ValueError("tree exceeds max depth")
        state[u] = 1
        hl = dfs(nodes[u]["left_idx"], depth + 1)
        hr = dfs(nodes[u]["right_idx"], depth + 1)
        h = max(hl, hr) + 1
        if h > WEBR_GBDT_MAX_DEPTH:
            raise ValueError("tree exceeds max depth")
        height[u] = h
        state[u] = 2
        return h

    for i in range(n):
        if state[i] == 0:
            dfs(i, 0)


def deserialize_wbrm(data: bytes) -> Dict[str, Any]:
    """Parse and strictly validate a WBRM v1 binary buffer."""
    if len(data) < struct.calcsize(HEADER_FMT):
        raise ValueError("truncated WBRM header")

    magic, version, num_features, num_trees, base_score, threshold, _reserved = (
        struct.unpack_from(HEADER_FMT, data, 0)
    )
    if magic != WEBR_GBDT_MAGIC:
        raise ValueError(f"bad WBRM magic: 0x{magic:08x}")
    if version != WEBR_GBDT_VERSION:
        raise ValueError(f"unsupported WBRM version: {version}")
    if not (1 <= num_features <= 256) or not (1 <= num_trees <= 4096):
        raise ValueError("invalid feature or tree count")

    offset = struct.calcsize(HEADER_FMT)
    sizes_bytes = num_trees * 2
    if len(data) < offset + sizes_bytes:
        raise ValueError("truncated tree_sizes")

    tree_sizes = list(struct.unpack_from(f"<{num_trees}H", data, offset))
    offset += sizes_bytes
    total_nodes = sum(tree_sizes)
    if any(sz == 0 for sz in tree_sizes) or total_nodes > 65536:
        raise ValueError("invalid tree_sizes")

    if len(data) < offset + total_nodes * 8:
        raise ValueError("truncated node array")

    trees: List[List[Dict[str, int]]] = []
    for sz in tree_sizes:
        tree_nodes: List[Dict[str, int]] = []
        for _ in range(sz):
            fidx, flags, thr, lidx, ridx = struct.unpack_from(NODE_FMT, data, offset)
            offset += 8
            tree_nodes.append(
                {
                    "feature_idx": fidx,
                    "flags": flags,
                    "threshold": thr,
                    "left_idx": lidx,
                    "right_idx": ridx,
                }
            )
        _validate_tree(tree_nodes, num_features)
        trees.append(tree_nodes)

    return {
        "num_features": num_features,
        "num_trees": num_trees,
        "base_score": base_score,
        "threshold": threshold,
        "trees": trees,
    }


def predict_wbrm(forest: Dict[str, Any], feats: Sequence[int]) -> int:
    """Pure-integer fixed-point GBDT inference matching webr_gbdt_predict()."""
    score = int(forest["base_score"])
    feat_count = len(feats)
    for tree in forest["trees"]:
        idx = 0
        sz = len(tree)
        for _ in range(WEBR_GBDT_MAX_DEPTH + 1):
            if idx >= sz:
                break
            node = tree[idx]
            if node["flags"] & WEBR_GBDT_NODE_LEAF:
                score += int(node["threshold"])
                break
            fidx = node["feature_idx"]
            fv = int(feats[fidx]) if fidx < feat_count else 0
            idx = node["left_idx"] if fv <= node["threshold"] else node["right_idx"]
    return score


# ---------------------------------------------------------------------------
# Pure-Python Logistic GBDT Trainer (Second-Order Newton CART Trees)
# ---------------------------------------------------------------------------

def _sigmoid(x: float) -> float:
    if x >= 30.0:
        return 1.0
    if x <= -30.0:
        return 0.0
    return 1.0 / (1.0 + math.exp(-x))


def _fit_tree(
    X: List[List[int]],
    grads: List[float],
    hess: List[float],
    indices: List[int],
    max_depth: int,
    reg_lambda: float,
    min_child_hess: float,
    learning_rate: float,
) -> List[Dict[str, int]]:
    """Build a compact quantized binary regression tree in array layout."""
    nodes: List[Dict[str, int]] = []
    num_features = len(X[0])

    def leaf_val(idxs: List[int]) -> int:
        g_sum = sum(grads[i] for i in idxs)
        h_sum = sum(hess[i] for i in idxs)
        weight = -learning_rate * g_sum / (h_sum + reg_lambda)
        return clamp_i16(int(round(weight * 1000.0)))

    def build(idxs: List[int], depth: int) -> int:
        node_pos = len(nodes)
        nodes.append(
            {
                "feature_idx": 0,
                "flags": WEBR_GBDT_NODE_LEAF,
                "threshold": leaf_val(idxs),
                "left_idx": 0,
                "right_idx": 0,
            }
        )
        if depth >= max_depth or len(idxs) < 8:
            return node_pos

        total_g = sum(grads[i] for i in idxs)
        total_h = sum(hess[i] for i in idxs)
        parent_gain = (total_g * total_g) / (total_h + reg_lambda)

        best_gain = 1e-6
        best_feat = -1
        best_thr = 0

        for f in range(num_features):
            pairs = sorted((X[i][f], grads[i], hess[i]) for i in idxs)
            g_left = 0.0
            h_left = 0.0
            n_p = len(pairs)
            for k in range(n_p - 1):
                val, g_i, h_i = pairs[k]
                g_left += g_i
                h_left += h_i
                next_val = pairs[k + 1][0]
                if val == next_val:
                    continue
                h_right = total_h - h_left
                if h_left < min_child_hess or h_right < min_child_hess:
                    continue
                g_right = total_g - g_left
                gain = (
                    (g_left * g_left) / (h_left + reg_lambda)
                    + (g_right * g_right) / (h_right + reg_lambda)
                    - parent_gain
                )
                if gain > best_gain:
                    best_gain = gain
                    best_feat = f
                    best_thr = clamp_i16((val + next_val) // 2)

        if best_feat < 0:
            return node_pos

        left_idxs = [i for i in idxs if X[i][best_feat] <= best_thr]
        right_idxs = [i for i in idxs if X[i][best_feat] > best_thr]
        if not left_idxs or not right_idxs:
            return node_pos

        left_pos = build(left_idxs, depth + 1)
        right_pos = build(right_idxs, depth + 1)
        nodes[node_pos] = {
            "feature_idx": best_feat,
            "flags": 0,
            "threshold": best_thr,
            "left_idx": left_pos,
            "right_idx": right_pos,
        }
        return node_pos

    build(indices, 0)
    return nodes


def train_gbdt(
    X: List[List[int]],
    y: List[int],
    num_trees: int = 16,
    max_depth: int = 3,
    learning_rate: float = 0.28,
    reg_lambda: float = 1.5,
) -> Dict[str, Any]:
    """Train a quantized logistic-loss GBDT forest using pure integer tree replay."""
    n = len(X)
    pos = sum(y)
    neg = n - pos
    p0 = max(1e-4, min(1.0 - 1e-4, pos / max(1, n)))
    base_score = clamp_i16(int(round(math.log(p0 / (1.0 - p0)) * 1000.0)))

    raw_scores = [base_score] * n
    trees: List[List[Dict[str, int]]] = []
    all_indices = list(range(n))

    for _ in range(num_trees):
        grads = [0.0] * n
        hess = [0.0] * n
        for i in range(n):
            prob = _sigmoid(raw_scores[i] / 1000.0)
            grads[i] = prob - float(y[i])
            hess[i] = max(prob * (1.0 - prob), 1e-4)

        tree = _fit_tree(
            X,
            grads,
            hess,
            all_indices,
            max_depth=max_depth,
            reg_lambda=reg_lambda,
            min_child_hess=1.0,
            learning_rate=learning_rate,
        )
        trees.append(tree)

        # Update scores using the exact quantized integer tree to eliminate drift!
        for i in range(n):
            idx = 0
            while not (tree[idx]["flags"] & WEBR_GBDT_NODE_LEAF):
                fv = X[i][tree[idx]["feature_idx"]]
                idx = (
                    tree[idx]["left_idx"]
                    if fv <= tree[idx]["threshold"]
                    else tree[idx]["right_idx"]
                )
            raw_scores[i] += tree[idx]["threshold"]

    return {
        "num_features": len(X[0]),
        "num_trees": len(trees),
        "base_score": base_score,
        "threshold": 0,
        "trees": trees,
    }


# ---------------------------------------------------------------------------
# Realistic Synthetic EN + CJK Web Block Corpus (All 24 Window Features)
# ---------------------------------------------------------------------------

def generate_synthetic_dataset(
    n_samples: int = 1200, seed: int = 42
) -> Tuple[List[List[int]], List[int]]:
    rng = random.Random(seed)
    X: List[List[int]] = []
    y: List[int] = []

    for i in range(n_samples):
        bucket = i % 16
        if bucket in (0, 1, 2):
            # English prose paragraph (middle or boundary: next to byline/heading/pre/newsletter/ad)
            tc = rng.randint(105, 520)
            wc = max(16, tc // rng.randint(5, 7))
            ld = rng.choice([0, 0, 0, rng.randint(20, 220)])
            pd = rng.randint(10, 45)
            depth = rng.randint(3, 10)
            tk = rng.choice([1, 5, 5])
            in_m = rng.choice([0, 0, 1])
            in_a = rng.choice([0, 0, 1])
            pos_s = rng.choice([0, 0, 6, 10, 14])
            # Include boundary paragraphs adjacent to short headings/<pre>/byline/newsletter!
            prev_tc = rng.choice([rng.randint(25, 75), rng.randint(85, 420), rng.randint(85, 420)])
            next_tc = rng.choice([rng.randint(30, 80), rng.randint(85, 420), rng.randint(85, 420)])
            feat = [
                tc, wc, ld, pd, depth, tk, in_m, in_a, 0, pos_s, 0, 0, 0,
                rng.randint(120, 880), 0, rng.randint(0, 60),
                prev_tc, rng.randint(0, 250), rng.choice([0, 0, 10]), 1,
                next_tc, rng.randint(0, 250), rng.choice([0, 0, 10]), 1,
            ]
            label = 1
        elif bucket in (3, 4):
            # Chinese / CJK prose paragraph in plain <div>
            cjk_words = rng.randint(35, 160)
            tc = cjk_words * 2 + rng.randint(2, 12)
            ld = rng.choice([0, 0, rng.randint(10, 160)])
            pd = rng.randint(10, 40)
            feat = [
                tc, cjk_words, ld, pd, rng.randint(3, 9), rng.choice([1, 5]),
                0, 0, 0, rng.choice([0, 0, 6]), 0, 0, 0,
                rng.randint(140, 850), 0, rng.randint(0, 40),
                rng.randint(90, 320), rng.randint(0, 100), 0, 1,
                rng.randint(90, 320), rng.randint(0, 100), 0, 1,
            ]
            label = 1
        elif bucket == 5:
            # Short genuine prose paragraph surrounded by sibling prose
            tc = rng.randint(48, 95)
            wc = rng.randint(9, 20)
            feat = [
                tc, wc, rng.randint(0, 120), rng.randint(12, 40), rng.randint(3, 8),
                rng.choice([1, 5]), 0, 0, 0, rng.choice([0, 6]), 0, 0, 0,
                rng.randint(200, 800), 0, rng.randint(0, 50),
                rng.randint(140, 360), rng.randint(0, 100), 0, 1,
                rng.randint(140, 360), rng.randint(0, 100), 0, 1,
            ]
            label = 1
        elif bucket == 6:
            # Blockquote or fenced <pre> code block inside article
            tc = rng.randint(40, 260)
            wc = rng.randint(8, 55)
            feat = [
                tc, wc, 0, rng.randint(5, 60), rng.randint(3, 8), 3,
                rng.choice([0, 1]), rng.choice([0, 1]), 0, rng.choice([0, 6]), 0, 0, 1,
                rng.randint(180, 820), 0, rng.randint(0, 150),
                rng.randint(110, 320), 0, 0, 1,
                rng.randint(110, 320), 0, 0, 1,
            ]
            label = 1
        elif bucket == 7:
            # Top navbar / breadcrumb link bar
            tc = rng.randint(12, 90)
            wc = rng.randint(2, 12)
            feat = [
                tc, wc, rng.randint(750, 1000), 0, rng.randint(2, 5),
                rng.choice([4, 5, 7]), 0, 0, rng.choice([0, 1]), 0,
                rng.choice([0, 6, 10, 14]), 0, 0, rng.randint(0, 90), 0, 0,
                rng.randint(10, 60), rng.randint(700, 1000), rng.choice([0, 10]), 1,
                rng.randint(10, 60), rng.randint(700, 1000), rng.choice([0, 10]), 1,
            ]
            label = 0
        elif bucket == 8:
            # Inline ad / sponsored promo box inside article parent!
            tc = rng.randint(45, 160)
            wc = rng.randint(7, 25)
            feat = [
                tc, wc, rng.randint(100, 650), rng.randint(0, 30), rng.randint(3, 7),
                5, 0, 0, 0, 0, rng.randint(10, 18), 0, 0, rng.randint(250, 750),
                rng.choice([0, 1]), rng.randint(0, 100),
                rng.randint(150, 320), 0, 0, 1,
                rng.randint(150, 320), 0, 0, 1,
            ]
            label = 0
        elif bucket == 9:
            # Cookie banner / newsletter signup form
            tc = rng.randint(50, 180)
            wc = rng.randint(8, 28)
            feat = [
                tc, wc, rng.randint(0, 250), rng.randint(8, 30), rng.randint(2, 6),
                5, 0, 0, 0, 0, rng.choice([0, 10, 14]), 0, 0,
                rng.choice([rng.randint(0, 80), rng.randint(880, 1000)]),
                rng.randint(1, 3), 0,
                rng.randint(20, 100), rng.randint(0, 500), rng.choice([0, 10]), 0,
                rng.randint(20, 100), rng.randint(0, 500), rng.choice([0, 10]), 0,
            ]
            label = 0
        elif bucket in (10, 11):
            # Sidebar trending / related stories cards
            tc = rng.randint(25, 120)
            wc = rng.randint(4, 22)
            feat = [
                tc, wc, rng.randint(680, 1000), rng.randint(0, 12), rng.randint(3, 8),
                rng.choice([4, 5]), 0, 0, rng.choice([0, 1]), 0,
                rng.choice([0, 6, 10, 16]), 0, 0, rng.randint(550, 960), 0,
                rng.randint(0, 80),
                rng.randint(20, 90), rng.randint(700, 1000), rng.choice([6, 10]), 1,
                rng.randint(20, 90), rng.randint(700, 1000), rng.choice([6, 10]), 1,
            ]
            label = 0
        elif bucket == 12:
            # Footer copyright & legal links
            tc = rng.randint(35, 130)
            wc = rng.randint(6, 22)
            feat = [
                tc, wc, rng.randint(200, 750), rng.randint(0, 25), rng.randint(2, 5),
                rng.choice([5, 7]), 0, 0, rng.choice([0, 1]), 0,
                rng.randint(10, 16), 0, 0, rng.randint(920, 1000), 0,
                rng.randint(30, 140),
                rng.randint(20, 80), rng.randint(400, 1000), 10, 0,
                0, 0, 0, 0,
            ]
            label = 0
        elif bucket in (13, 14):
            # Hacker News / listing title & metadata cells
            if bucket == 13:
                feat = [
                    rng.randint(25, 95), rng.randint(4, 15), rng.randint(750, 1000),
                    0, rng.randint(4, 7), rng.choice([4, 6]), 0, 0, 0, 0, 0, 0, 0,
                    rng.randint(50, 950), 0, rng.randint(0, 120),
                    rng.randint(25, 65), rng.randint(300, 900), 0, 1,
                    rng.randint(25, 65), rng.randint(300, 900), 0, 1,
                ]
            else:
                feat = [
                    rng.randint(28, 65), rng.randint(6, 12), rng.randint(250, 600),
                    0, rng.randint(4, 7), 6, 0, 0, 0, 0, 0, 0, 0,
                    rng.randint(50, 950), 0, rng.randint(90, 280),
                    rng.randint(35, 85), rng.randint(800, 1000), 0, 0,
                    rng.randint(35, 85), rng.randint(800, 1000), 0, 0,
                ]
            label = 0
        else:
            # Byline / short widget heading / stub
            feat = [
                rng.randint(8, 42), rng.randint(2, 8), rng.randint(0, 500),
                rng.randint(0, 20), rng.randint(3, 7), rng.choice([2, 5]),
                0, 0, 0, 0, rng.choice([6, 10]), rng.choice([0, 1]), 0,
                rng.randint(50, 900), 0, rng.randint(0, 200),
                rng.randint(15, 70), rng.randint(0, 900), rng.choice([0, 6]), 0,
                rng.randint(20, 120), rng.randint(0, 900), rng.choice([0, 6]), 0,
            ]
            label = 0

        X.append(feat)
        y.append(label)

    return X, y


def load_jsonl_dataset(path: str) -> Tuple[List[List[int]], List[int]]:
    X: List[List[int]] = []
    y: List[int] = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            feats = [clamp_i16(int(v)) for v in obj["features"]]
            if len(feats) != WEBR_READER_FEAT_COUNT:
                raise ValueError(f"expected {WEBR_READER_FEAT_COUNT} features, got {len(feats)}")
            X.append(feats)
            y.append(1 if int(obj["label"]) > 0 else 0)
    return X, y


def run_self_test() -> int:
    X_train, y_train = generate_synthetic_dataset(n_samples=1200, seed=42)
    X_test, y_test = generate_synthetic_dataset(n_samples=400, seed=1337)

    forest = train_gbdt(X_train, y_train, num_trees=16, max_depth=3)
    raw = serialize_wbrm(forest)
    parsed = deserialize_wbrm(raw)
    raw2 = serialize_wbrm(parsed)
    assert raw == raw2, "WBRM round-trip byte mismatch!"

    correct = 0
    for feats, label in zip(X_test, y_test):
        pred = 1 if predict_wbrm(parsed, feats) > parsed["threshold"] else 0
        if pred == label:
            correct += 1
    acc = correct / len(y_test)
    assert acc >= 0.96, f"expected >= 96% test accuracy, got {acc:.2%}"

    # Verify canonical archetypes explicitly
    en_prose = [220, 35, 0, 22, 4, 5, 0, 0, 0, 0, 0, 0, 0, 450, 0, 0, 180, 0, 0, 1, 200, 0, 0, 1]
    zh_prose = [160, 78, 0, 18, 4, 5, 0, 0, 0, 0, 0, 0, 0, 500, 0, 0, 150, 0, 0, 1, 140, 0, 0, 1]
    inline_ad = [95, 16, 250, 10, 4, 5, 0, 0, 0, 0, 10, 0, 0, 500, 0, 20, 200, 0, 0, 1, 200, 0, 0, 1]
    cookie_box = [90, 15, 100, 15, 3, 5, 0, 0, 0, 0, 10, 0, 0, 950, 2, 0, 40, 500, 10, 0, 0, 0, 0, 0]
    hn_row = [64, 10, 920, 0, 5, 6, 0, 0, 0, 0, 0, 0, 0, 400, 0, 30, 45, 500, 0, 1, 45, 500, 0, 1]

    assert predict_wbrm(parsed, en_prose) > parsed["threshold"], "EN prose misclassified"
    assert predict_wbrm(parsed, zh_prose) > parsed["threshold"], "CJK prose misclassified"
    assert predict_wbrm(parsed, inline_ad) <= parsed["threshold"], "Inline ad misclassified"
    assert predict_wbrm(parsed, cookie_box) <= parsed["threshold"], "Cookie box misclassified"
    assert predict_wbrm(parsed, hn_row) <= parsed["threshold"], "HN listing row misclassified"

    total_nodes = sum(len(t) for t in parsed["trees"])
    print(
        f"[PASS] train_reader_gbdt.py --self-test | "
        f"trees={parsed['num_trees']} nodes={total_nodes} bytes={len(raw)} "
        f"test_acc={acc:.2%} (en={predict_wbrm(parsed, en_prose)}, "
        f"zh={predict_wbrm(parsed, zh_prose)}, ad={predict_wbrm(parsed, inline_ad)}, "
        f"cookie={predict_wbrm(parsed, cookie_box)}, hn={predict_wbrm(parsed, hn_row)})"
    )
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="WebR RFC-0006 Quantized GBDT Reader Trainer")
    ap.add_argument("--self-test", action="store_true", help="Run round-trip & accuracy self-test")
    ap.add_argument("--train", action="store_true", help="Train a WBRM v1 model")
    ap.add_argument("--dataset", type=str, default=None, help="Optional JSONL dataset path")
    ap.add_argument("--out", type=str, default=None, help="Output .webrm file path")
    ap.add_argument("--trees", type=int, default=16, help="Number of boosting trees (default 16)")
    ap.add_argument("--depth", type=int, default=3, help="Max tree depth (default 3)")
    ap.add_argument("--inspect", type=str, default=None, help="Validate & inspect a .webrm file")
    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if args.inspect:
        with open(args.inspect, "rb") as fh:
            data = fh.read()
        parsed = deserialize_wbrm(data)
        total_nodes = sum(len(t) for t in parsed["trees"])
        print(
            f"WBRM v1 valid: {args.inspect} | size={len(data)} B | "
            f"features={parsed['num_features']} | trees={parsed['num_trees']} | "
            f"nodes={total_nodes} | base={parsed['base_score']} | thr={parsed['threshold']}"
        )
        return 0

    if args.train:
        if args.dataset:
            X, y = load_jsonl_dataset(args.dataset)
        else:
            X, y = generate_synthetic_dataset(n_samples=1600, seed=42)
        forest = train_gbdt(X, y, num_trees=args.trees, max_depth=args.depth)
        raw = serialize_wbrm(forest)
        _ = deserialize_wbrm(raw)  # verify valid
        if args.out:
            os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
            with open(args.out, "wb") as fh:
                fh.write(raw)
            print(f"Wrote {args.out} ({len(raw)} bytes, {args.trees} trees)")
        else:
            print(f"Trained {args.trees} trees ({len(raw)} bytes); pass --out to save")
        return 0

    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
