#!/usr/bin/env python3
"""Offline FP32 oracle for the private 8-wide transformer fixture.

The generator never reads a device result.  Every rounding point below is
explicit so the generated bits remain independent of the GPU implementation.
"""

import argparse
import math
from pathlib import Path
import struct

H, D, F, VOCAB, MAX_SEQ, LAYERS = 8, 4, 12, 8, 8, 6
LAYER_WORDS = 0x830 // 4
FIELDS = (("n1", 8), ("q", 8), ("k", 4), ("v", 4),
          ("qr", 8), ("kr", 4), ("scores", 16), ("probs", 16),
          ("attention", 8), ("o", 8), ("resid1", 8),
          ("n2", 8), ("gate", 12), ("up", 12),
          ("swiglu", 12), ("down", 8), ("final", 8))


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def bits(value):
    return struct.unpack("<I", struct.pack("<f", f32(value)))[0]


def weight_table():
    all_layers = []
    for layer in range(LAYERS):
        words = [0] * LAYER_WORDS
        # The 4 KiB layer slots are distinct; diagonal factors vary by layer.
        factor = f32((layer + 1) / 16)
        for row in range(H):
            words[0x000 // 4 + row * H + row] = bits(factor)
            words[0x200 // 4 + row * H + row] = bits(factor)
            for col in range(D):
                if row == col:
                    words[0x100 // 4 + row * D + col] = bits(factor)
                    words[0x180 // 4 + row * D + col] = bits(f32(2 * factor))
            for col in range(F):
                if row == col % H:
                    words[0x300 // 4 + row * F + col] = bits(factor)
                    words[0x480 // 4 + row * F + col] = bits(f32(2 * factor))
        for row in range(F):
            if row < H:
                words[0x600 // 4 + row * H + row] = bits(factor)
        for col in range(H):
            words[0x780 // 4 + col] = bits(0.125)
        for col in range(D):
            words[0x7a0 // 4 + col] = bits(0.25)
            words[0x7b0 // 4 + col] = bits(0.5)
        for col in range(F):
            words[0x7c0 // 4 + col] = bits(0.25)
            words[0x7f0 // 4 + col] = bits(0.5)
        all_layers.append(words)
    return all_layers


def gemv(words, at, x, n, bias_at=None):
    y = [0.0] * n
    for col in range(n):
        total = f32(struct.unpack("<f", struct.pack("<I", words[bias_at // 4 + col]))[0]) if bias_at is not None else 0.0
        for row, value in enumerate(x):
            weight = struct.unpack("<f", struct.pack("<I", words[at // 4 + row * n + col]))[0]
            total = f32(total + f32(weight * value))
        y[col] = total
    return y


def norm(x):
    total = 0.0
    for value in x:
        total = f32(total + f32(value * value))
    mean = f32(total / f32(H))
    root = f32(math.sqrt(f32(mean + f32(1e-5))))
    inv = f32(f32(1.0) / root)
    return [f32(f32(value * 1.0) * inv) for value in x]


def layer_step(words, x, position, k_cache, v_cache, rope):
    e = {}
    e["n1"] = norm(x)
    e["q"] = gemv(words, 0x000, e["n1"], H, 0x780)
    e["k"] = gemv(words, 0x100, e["n1"], D, 0x7a0)
    e["v"] = gemv(words, 0x180, e["n1"], D, 0x7b0)
    sin, cos = rope[position][:2], rope[position][2:]
    def rotate(vector):
        output = [0.0] * len(vector)
        for head in range(len(vector) // D):
            for j in range(D // 2):
                a, b = vector[head * D + j], vector[head * D + j + D // 2]
                output[head * D + j] = f32(f32(a * cos[j]) - f32(b * sin[j]))
                output[head * D + j + D // 2] = f32(f32(b * cos[j]) + f32(a * sin[j]))
        return output
    e["qr"], e["kr"] = rotate(e["q"]), rotate(e["k"])
    k_cache.append(e["kr"])
    v_cache.append(e["v"])
    e["scores"], e["probs"], e["attention"] = [0.0] * 16, [0.0] * 16, [0.0] * H
    for head in range(2):
        scores = []
        for key in k_cache:
            total = 0.0
            for j in range(D):
                total = f32(total + f32(e["qr"][head * D + j] * key[j]))
            scores.append(f32(total * 0.5))
        highest = max(scores)
        exps = [f32(math.exp(f32(value - highest))) for value in scores]
        denom = 0.0
        for value in exps:
            denom = f32(denom + value)
        probs = [f32(value / denom) for value in exps]
        for p, value in enumerate(scores):
            e["scores"][head * MAX_SEQ + p] = value
            e["probs"][head * MAX_SEQ + p] = probs[p]
        for j in range(D):
            total = 0.0
            for p, value in enumerate(probs):
                total = f32(total + f32(value * v_cache[p][j]))
            e["attention"][head * D + j] = total
    e["o"] = gemv(words, 0x200, e["attention"], H)
    e["resid1"] = [f32(a + b) for a, b in zip(e["o"], x)]
    e["n2"] = norm(e["resid1"])
    e["gate"] = gemv(words, 0x300, e["n2"], F, 0x7c0)
    e["up"] = gemv(words, 0x480, e["n2"], F, 0x7f0)
    e["swiglu"] = [f32(f32(g / f32(1.0 + f32(math.exp(f32(-g))))) * u)
                   for g, u in zip(e["gate"], e["up"])]
    e["down"] = gemv(words, 0x600, e["swiglu"], H)
    e["final"] = [f32(a + b) for a, b in zip(e["down"], e["resid1"])]
    return e


def emit_array(name, values, suffix=""):
    out = [f"static const unsigned int {name}{suffix} = {{"]
    def flatten(items):
        for item in items:
            if isinstance(item, list):
                yield from flatten(item)
            else:
                yield item
    flat = list(flatten(values))
    for at in range(0, len(flat), 8):
        out.append("    " + ", ".join(f"0x{value:08x}U" for value in flat[at:at + 8]) + ",")
    out.append("};")
    return out


def generate(path):
    words = weight_table()
    rope = [[0.0, 0.0, 1.0, 1.0], [1.0, 1.0, 0.0, 0.0],
            [0.0, 0.0, -1.0, -1.0], [-1.0, -1.0, 0.0, 0.0]] * 2
    embedding = [[1.0 if j == token else 0.0 for j in range(H)]
                 for token in range(VOCAB)]
    cache_k, cache_v = [], []
    expected = [layer_step(words[0], embedding[0], p, cache_k, cache_v, rope)
                for p in range(2)]
    head = [0] * (H * VOCAB)
    next_by_input = [1, 7, 3, 7, 5, 7, 6, 7]
    for row, next_token in enumerate(next_by_input):
        head[row * VOCAB + next_token] = bits(2.0)
    prompts = [[4, 0], [5, 2]]
    generated, generated_logits, generated_hidden = [], [], []
    for prompt in prompts:
        keys, values = [], []
        for position, token in enumerate(prompt):
            current = layer_step(words[0], embedding[token], position,
                                 keys, values, rope)
        tokens, logits_list, hidden_list = [], [], []
        for number in range(2):
            hidden = norm(current["final"])
            logits = gemv(head, 0, hidden, VOCAB)
            token = max(range(VOCAB), key=lambda i: logits[i])
            tokens.append(token)
            logits_list.append([bits(v) for v in logits])
            hidden_list.append([bits(v) for v in hidden])
            if token == 7 or number == 1:
                break
            current = layer_step(words[0], embedding[token],
                                 len(prompt) + number, keys, values, rope)
        generated.append(tokens)
        generated_logits.append(logits_list)
        generated_hidden.append(hidden_list)
    if any(len(tokens) != 2 or tokens[-1] != 7 for tokens in generated):
        raise SystemExit("fixture must yield two generated tokens and natural EOS")
    six_head = head.copy()
    six_head[1] = bits(3.0)
    six_keys, six_values = [[] for _ in range(LAYERS)], [[] for _ in range(LAYERS)]
    six_layers, six_tokens, six_logits = [], [], []
    for position in range(3):
        token = prompts[0][position] if position < 2 else six_tokens[0]
        x = embedding[token]
        position_layers = []
        for layer in range(LAYERS):
            current = layer_step(words[layer], x, position,
                                 six_keys[layer], six_values[layer], rope)
            x = current["final"]
            position_layers.append([bits(value) for value in x])
        six_layers.append(position_layers)
        if position >= 1:
            logits = gemv(six_head, 0, norm(x), VOCAB)
            six_logits.append([bits(value) for value in logits])
            six_tokens.append(max(range(VOCAB), key=lambda i: logits[i]))
    if six_tokens != [1, 7]:
        raise SystemExit("six-layer fixture must decode once and reach EOS")
    lines = ["/* Generated solely by transformer_oracle.py; no GPU readback. */",
             "#ifndef RVOS_TUTORIAL_TRANSFORMER_ORACLE_GENERATED_H",
             "#define RVOS_TUTORIAL_TRANSFORMER_ORACLE_GENERATED_H"]
    lines += emit_array("tu_t_weights", words, "[6][524]")
    lines += emit_array("tu_t_embedding", [[bits(v) for v in row] for row in embedding], "[8][8]")
    lines += emit_array("tu_t_gamma", [bits(1.0)] * H, "[8]")
    lines += emit_array("tu_t_rope", [[bits(v) for v in row] for row in rope], "[8][4]")
    lines += emit_array("tu_t_head", head, "[8][8]")
    lines += emit_array("tu_t_six_head", six_head, "[8][8]")
    lines += emit_array("tu_t_prompts", prompts, "[2][2]")
    lines += emit_array("tu_t_generated", generated, "[2][2]")
    lines += emit_array("tu_t_generated_logits", generated_logits, "[2][2][8]")
    lines += emit_array("tu_t_generated_hidden", generated_hidden, "[2][2][8]")
    lines += emit_array("tu_t_six_layers", six_layers, "[3][6][8]")
    lines += emit_array("tu_t_six_tokens", six_tokens, "[2]")
    lines += emit_array("tu_t_six_logits", six_logits, "[2][8]")
    for field, length in FIELDS:
        lines += emit_array(f"tu_t_expected_{field}",
                            [[bits(value) for value in item[field]] for item in expected],
                            f"[2][{length}]")
    lines += ["#endif", ""]
    path.write_text("\n".join(lines))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--header", required=True, type=Path)
    generate(parser.parse_args().header)
