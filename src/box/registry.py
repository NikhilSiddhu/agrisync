"""The protocol registry: protocol/1.7/{fields,settings,manifest}.json.

The JSON files are the contract, shared with the firmware's host tests. This
module only loads them (once) and hands out copies, so a caller cannot edit
the contract in memory.
"""
import copy
import json
from functools import lru_cache
from pathlib import Path
from typing import Optional, TypedDict

PROTOCOL_DIR = Path(__file__).resolve().parents[2] / "protocol" / "1.7"


class FieldSpec(TypedDict, total=False):
    type: str                      # "float" | "int" | "str" | "object"
    unit: str
    min: Optional[float]
    max: Optional[float]
    nullable: bool
    owner: str                     # sampler | supervisor | comms
    enum: list                     # str fields with a closed set of values
    pattern: str                   # str fields with a fixed shape (regular expression)
    optional: bool                 # the box may leave the key out (alerts-only fields)
    doc: str


@lru_cache(maxsize=None)
def _load(name: str) -> dict:
    return json.loads((PROTOCOL_DIR / f"{name}.json").read_text(encoding="utf-8"))


def fields() -> "dict[str, FieldSpec]":
    return copy.deepcopy(_load("fields")["fields"])


def settings_order() -> list:
    return list(_load("settings")["order"])


def settings_spec() -> dict:
    return copy.deepcopy(_load("settings")["keys"])


def manifest_order() -> list:
    return list(_load("manifest")["order"])


def manifest_hw() -> str:
    return _load("manifest")["hw"]


def batch_spec() -> dict:
    """The two /batch body shapes: a plain array of readings, or the object form
    that can also carry `lost` ranges."""
    return copy.deepcopy(_load("fields")["batch"])
