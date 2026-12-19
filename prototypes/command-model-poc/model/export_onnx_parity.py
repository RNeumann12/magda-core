"""Build Python parity expectations from a deployed ONNX command-model bundle.

Run from the prototype directory with numpy, onnxruntime, tokenizers and lark:
    python -m model.export_onnx_parity --bundle path/to/bundle

This exercises the deployed graph with Hugging Face tokenization and the Python
DSL reconstruction. The original export_onnx module also compares against a
PyTorch checkpoint when one is available.
"""

import argparse
import json
from pathlib import Path

import numpy as np
import onnxruntime as ort
from tokenizers import Tokenizer

from dataset.tagging import reconstruct, tokenize
from magda_dsl import dsl


def canonical_word(word):
    if word.startswith("@"):
        return "<alias.param>" if "." in word else "<alias>"
    return word


def build_reference(bundle):
    maps = json.loads((bundle / "maps.json").read_text(encoding="utf-8"))
    intents = {index: name for name, index in maps["intents"].items()}
    tags = {index: name for name, index in maps["tags"].items()}
    tokenizer = Tokenizer.from_file(str(bundle / "tokenizer.json"))
    tokenizer.no_padding()
    tokenizer.enable_truncation(max_length=maps["max_len"])
    options = ort.SessionOptions()
    options.intra_op_num_threads = 4
    session = ort.InferenceSession(str(bundle / "command_model.onnx"), options,
                                   providers=["CPUExecutionProvider"])

    cases = []
    eval_dir = Path(__file__).resolve().parents[1] / "eval"
    for name in ("testset.jsonl", "ood_testset.jsonl", "dev_testset.jsonl"):
        with (eval_dir / name).open(encoding="utf-8") as rows:
            for line in rows:
                if not line.strip():
                    continue
                text = json.loads(line)["input"]
                words = tokenize(text)
                if not words:
                    cases.append({"set": name, "input": text, "expected": ""})
                    continue
                encoded = tokenizer.encode([canonical_word(word) for word in words],
                                           is_pretokenized=True)
                intent_logits, slot_logits = session.run(["intent_logits", "slot_logits"], {
                    "input_ids": np.asarray([encoded.ids], dtype=np.int64),
                    "attention_mask": np.asarray([encoded.attention_mask], dtype=np.int64),
                })
                first = {}
                for position, word in enumerate(encoded.word_ids):
                    if word is not None:
                        first.setdefault(word, position)
                tag_ids = slot_logits[0].argmax(axis=-1)
                aligned = [tags[int(tag_ids[first[i]])] if i in first else "O"
                           for i in range(len(words))]
                intent = intents[int(intent_logits[0].argmax())]
                try:
                    expected = dsl.render(reconstruct(intent, words, aligned))
                except Exception:
                    # Match export_onnx's output for a prediction the DSL cannot represent.
                    expected = ""
                cases.append({"set": name, "input": text, "expected": expected})
    return cases


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, required=True)
    args = parser.parse_args()
    output = args.bundle / "parity_cases.json"
    cases = build_reference(args.bundle)
    output.write_text(json.dumps(cases, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    print(f"Wrote {len(cases)} Python ONNX parity cases to {output}")
