"""Jira's error envelope."""

from __future__ import annotations

from flask import Response, jsonify


def error(status: int, /, *messages: str, **fields: str) -> Response:
    response = jsonify({"errorMessages": list(messages), "errors": fields})
    response.status_code = status
    return response


class ApiError(Exception):
    def __init__(self, status: int, /, *messages: str, **fields: str) -> None:
        super().__init__(status, *messages)
        self.status, self.messages, self.fields = status, messages, fields

    def response(self) -> Response:
        return error(self.status, *self.messages, **self.fields)


class BareError(ApiError):
    """Observed for issue/bulkfetch: a list of messages without the envelope."""

    def response(self) -> Response:
        response = jsonify(list(self.messages))
        response.status_code = self.status
        return response
