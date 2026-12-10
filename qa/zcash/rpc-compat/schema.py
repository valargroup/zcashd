"""Extract the schema of a JSON-RPC response: its key paths, value types, and key order.

A path names one position in a response. `$` is the response itself, `.key` steps into
an object, and `[]` steps into every element of an array, so the elements of an array
share one path. A map path (`MAP_PATHS`) is an object whose keys are data, such as the
txids `getrawmempool true` returns; its keys all become `*`.

For each path the schema holds the set of JSON types seen there, for objects every
distinct key order seen there, and the path and key that lead to it. A key that holds a
`.` or `[` is written in JSON quotes, so a path names one position.
"""
from decimal import Decimal
import fnmatch
import json
import re

# Objects whose keys are data rather than field names, by method. Each pattern is matched
# against the object's path with fnmatch.
MAP_PATHS = {
    "getrawmempool": ["$"],
    "getpeerinfo": ["$[].bytessent_per_msg", "$[].bytesrecv_per_msg"],
}


def json_type(value):
    """The JSON type name of a value that json.load(parse_float=Decimal) returned."""
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "bool"
    if isinstance(value, int):
        return "int"
    if isinstance(value, (Decimal, float)):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    raise TypeError(f"not a JSON value: {value!r}")


def is_map(method, path):
    return any(fnmatch.fnmatchcase(path, pattern) for pattern in MAP_PATHS.get(method, ()))


def extract(value, method=""):
    """Returns {path: {"types", "orders", "parent", "key"}} for a response.

    `types` is the sorted list of type names, `orders` the distinct key lists of the
    objects at the path, `parent` the path that holds this one (None for `$`), and `key`
    the object key that leads here (None for `$` and array elements).
    """
    schema = {}

    def walk(node, path, up=None, key=None):
        entry = schema.setdefault(path, {"types": set(), "orders": [], "parent": up, "key": key})
        kind = json_type(node)
        entry["types"].add(kind)
        if kind == "object":
            if is_map(method, path):
                for child in node.values():
                    walk(child, path + ".*", path, "*")
                return
            keys = list(node)
            if keys not in entry["orders"]:
                entry["orders"].append(keys)
            for name in keys:
                walk(node[name], f"{path}.{step(name)}", path, name)
        elif kind == "array":
            for child in node:
                walk(child, path + "[]", path)

    walk(value, "$")
    for entry in schema.values():
        entry["types"] = sorted(entry["types"])
    return schema


def step(key):
    """A key as it appears in a path."""
    return json.dumps(key) if any(c in key for c in '.[]"*') else key


_NUMBER = "\u0000number:"


def dumps(value, **kwargs):
    """json.dumps that writes a Decimal as a JSON number with its exact digits."""
    def default(item):
        if isinstance(item, Decimal):
            return _NUMBER + str(item)
        raise TypeError(f"not a JSON value: {item!r}")
    text = json.dumps(value, default=default, **kwargs)
    return re.sub(r'"\\u0000number:([^"]*)"', r"\1", text)
