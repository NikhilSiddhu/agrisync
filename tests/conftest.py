"""Shared pytest hooks."""
import os

import pytest


def pytest_collection_modifyitems(config, items):
    """Skip tests marked `mongo` unless MONGO_TEST_URI points at a real server."""
    if os.environ.get("MONGO_TEST_URI"):
        return
    skip = pytest.mark.skip(reason="MONGO_TEST_URI not set")
    for item in items:
        if "mongo" in item.keywords:
            item.add_marker(skip)


def _allow_sort_in_mongomock_bulk_updates():
    """pymongo 4.14+ passes `sort=` through bulk UpdateOne; mongomock does not know it.

    The tests never rely on sort order inside a bulk update, so drop it.

    NOTE: production code must not pass `sort` to a bulk UpdateOne. This shim
    discards it, so a test could not tell if it were ignored.
    """
    from mongomock.collection import BulkOperationBuilder

    original = BulkOperationBuilder.add_update

    def add_update(self, *args, sort=None, **kwargs):
        return original(self, *args, **kwargs)

    BulkOperationBuilder.add_update = add_update


_allow_sort_in_mongomock_bulk_updates()
