"""A tiny compatibility layer for rclpy's logger.

``RcutilsLogger.info(message)`` takes exactly one positional argument; unlike
Python's logging it does not do ``%``-style lazy formatting. The bridge code
uses the familiar ``logger.info("x=%s", x)`` form, so this node base wraps the
rclpy logger and formats the message before handing it over.
"""
from __future__ import annotations

from rclpy.node import Node as _RclpyNode


class CompatLogger:
    __slots__ = ("_logger",)

    def __init__(self, logger) -> None:
        self._logger = logger

    @staticmethod
    def _format(message, args) -> str:
        if not args:
            return message
        try:
            return message % args
        except (TypeError, ValueError):
            return " ".join([str(message), *(str(a) for a in args)])

    def debug(self, message, *args, **kwargs):
        self._logger.debug(self._format(message, args), **kwargs)

    def info(self, message, *args, **kwargs):
        self._logger.info(self._format(message, args), **kwargs)

    def warning(self, message, *args, **kwargs):
        self._logger.warning(self._format(message, args), **kwargs)

    def error(self, message, *args, **kwargs):
        self._logger.error(self._format(message, args), **kwargs)

    def fatal(self, message, *args, **kwargs):
        self._logger.fatal(self._format(message, args), **kwargs)

    def __getattr__(self, name):
        return getattr(self._logger, name)


class CompatNode(_RclpyNode):
    """Node whose logger accepts Python-style ``%`` formatting arguments."""

    def get_logger(self):
        real = super().get_logger()
        cached = getattr(self, "_compat_logger", None)
        if cached is None or cached._logger is not real:
            cached = CompatLogger(real)
            self._compat_logger = cached
        return cached