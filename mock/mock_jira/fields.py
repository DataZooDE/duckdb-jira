"""The fields of the mock site: GET /field, how each one is stored, and its JQL clause names."""

from __future__ import annotations

from dataclasses import dataclass

TYPES = "com.atlassian.jira.plugin.system.customfieldtypes:"


@dataclass(frozen=True)
class Field:
    id: str
    name: str
    kind: str  # text, adf, number, date, datetime, user, name, option, options, labels, names, sprints, issue, project, json, category, subtasks, links, files
    schema: dict | None
    clauses: tuple[str, ...] = ()
    options: tuple[str, ...] = ()
    screen: bool = True  # can be set by a create or an edit

    @property
    def custom(self) -> bool:
        return self.id.startswith("customfield_")

    @property
    def number(self) -> int:
        return int(self.id.removeprefix("customfield_"))

    def option_id(self, value: str) -> str:
        return str(self.number * 10 + self.options.index(value))

    def describe(self) -> dict:
        names = list(self.clauses)
        if self.custom:
            names = [f"cf[{self.number}]", self.name]
        out = {"id": self.id, "key": self.id, "name": self.name, "custom": self.custom, "orderable": self.screen,
               "navigable": True, "searchable": bool(names), "clauseNames": names}
        return out | ({"schema": self.schema} if self.schema else {})


def _system(id: str, name: str, kind: str, type: str | None, clauses: str = "", items: str = "", screen: bool = True) -> Field:
    schema = {"type": type, **({"items": items} if items else {}), "system": id} if type else None
    return Field(id, name, kind, schema, tuple(clauses.split()), screen=screen)


def _custom(number: int, name: str, kind: str, type: str, plugin: str, items: str = "", options: tuple[str, ...] = (),
            screen: bool = True) -> Field:
    custom = plugin if ":" in plugin else TYPES + plugin
    schema = {"type": type, **({"items": items} if items else {}), "custom": custom, "customId": number}
    return Field(f"customfield_{number}", name, kind, schema, options=options, screen=screen)


FIELDS = [
    _system("issuekey", "Key", "issue", None, "id issue issuekey key", screen=False),
    _system("project", "Project", "project", "project", "project"),
    _system("issuetype", "Issue Type", "name", "issuetype", "issuetype type"),
    _system("summary", "Summary", "text", "string", "summary"),
    _system("description", "Description", "adf", "string", "description"),
    _system("environment", "Environment", "adf", "string", "environment"),
    _system("status", "Status", "name", "status", "status", screen=False),
    Field("statusCategory", "Status Category", "category", {"type": "statusCategory", "system": "statusCategory"},
          ("statusCategory",), screen=False),
    _system("priority", "Priority", "name", "priority", "priority"),
    _system("resolution", "Resolution", "name", "resolution", "resolution", screen=False),
    _system("assignee", "Assignee", "user", "user", "assignee"),
    _system("reporter", "Reporter", "user", "user", "reporter"),
    _system("creator", "Creator", "user", "user", "creator", screen=False),
    _system("parent", "Parent", "issue", None, "parent"),
    _system("subtasks", "Sub-tasks", "subtasks", "array", items="issuelinks", screen=False),
    _system("issuelinks", "Linked Issues", "links", "array", items="issuelinks", screen=False),
    _system("labels", "Labels", "labels", "array", "labels", "string"),
    _system("fixVersions", "Fix versions", "names", "array", "fixVersion", "version"),
    _system("versions", "Affects versions", "names", "array", "affectedVersion", "version"),
    _system("components", "Components", "names", "array", "component", "component"),
    _system("created", "Created", "datetime", "datetime", "created createdDate", screen=False),
    _system("updated", "Updated", "datetime", "datetime", "updated updatedDate", screen=False),
    _system("resolutiondate", "Resolved", "datetime", "datetime", "resolutiondate resolved", screen=False),
    _system("statuscategorychangedate", "Status category changed", "datetime", "datetime", "statusCategoryChangedDate",
            screen=False),
    _system("duedate", "Due date", "date", "date", "due duedate"),
    _system("timespent", "Time Spent", "number", "number", screen=False),
    _system("comment", "Comment", "json", "comments-page", screen=False),
    _system("worklog", "Log Work", "json", "array", "", "worklog", screen=False),
    _system("attachment", "Attachment", "files", "array", "attachments", "attachment", screen=False),
    _custom(10016, "Story Points", "number", "number", "float"),
    _custom(10020, "Sprint", "sprints", "array", "com.pyxis.greenhopper.jira:gh-sprint", "json"),
    _custom(10030, "Customer Tier", "option", "option", "select", options=("Bronze", "Silver", "Gold")),
    _custom(10031, "Regions", "options", "array", "multiselect", "option", ("EMEA", "APAC", "Nord- & Südamerika")),
    _custom(10032, "Reviewer", "user", "user", "userpicker"),
    _custom(10033, "Go-live", "date", "date", "datepicker"),
    _custom(10034, "Promised at", "datetime", "datetime", "datetime"),
    _custom(10035, "Severity", "option", "option", "select", options=("S1", "S2", "S3")),
    _custom(10036, "Severity", "number", "number", "float"),
    _custom(10037, "Root cause", "adf", "string", "textarea"),
    _custom(10038, "Kühlmittel-Typ", "text", "string", "textfield"),
    _custom(10042, "Old points", "number", "number", "float", screen=False),
]

BY_ID = {f.id: f for f in FIELDS}

SQL_TYPES = {
    "text": "VARCHAR", "adf": "VARCHAR", "number": "DOUBLE", "date": "DATE", "datetime": "TIMESTAMP", "user": "VARCHAR",
    "name": "BIGINT", "option": "VARCHAR", "options": "VARCHAR[]", "labels": "VARCHAR[]", "names": "BIGINT[]",
    "sprints": "BIGINT[]", "issue": "BIGINT", "project": "BIGINT",
}
STORED = [f for f in FIELDS if f.kind not in ("json", "category", "subtasks", "links", "files") and f.id != "issuekey"]  # the others are computed
