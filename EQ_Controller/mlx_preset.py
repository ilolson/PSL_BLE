"""Generate a preset using model weights already on this Mac."""

import json
import sys
from pathlib import Path

from mlx_lm import generate, load
from mlx_lm.sample_utils import make_sampler

model_path = Path(sys.argv[1]).expanduser()
if not model_path.is_dir():
    sys.exit(f"Local MLX model folder does not exist: {model_path}")

model, tokenizer = load(str(model_path))
prompt = tokenizer.apply_chat_template(
    [{
        "role": "user",
        "content": (
            "Convert the listening request below into a stereo parametric EQ preset. "
            'Return only JSON in this format: {"bands":[{"hz":100,"db":2,"q":0.7}]}. '
            "Use at most three peaking filters. Ranges: hz 30 to 18000, db -12 to 6, "
            "q 0.2 to 8. Use moderate gains and broad Q for tonal edits. "
            'For flat sound return {"bands":[]}. Output JSON without Markdown.\n'
            "Listening request: " + sys.argv[2]
        ),
    }],
    tokenize=False,
    add_generation_prompt=True,
    enable_thinking=False,
)
output = generate(model, tokenizer, prompt=prompt, max_tokens=384, sampler=make_sampler(temp=0.0))
output = output.strip()
if "</think>" in output:
    output = output.rsplit("</think>", 1)[1].strip()
if output.startswith("```json") and output.endswith("```"):
    output = output[7:-3].strip()
print(json.dumps(json.loads(output), allow_nan=False))
