-- What you may have to change for your site. run.sh reads this file before every step.
SET VARIABLE support_project = 'SUP';        -- where customers complain
SET VARIABLE dev_project     = 'DEV';        -- where the bugs are
SET VARIABLE customer_field  = 'customer';   -- column of j.issues that names the customer (a text field)
SET VARIABLE bug_types       = ['Bug'];
-- link types that mean "this complaint waits for that bug", and the one that means "same case as that complaint"
SET VARIABLE link_types      = ['Blocks', 'Problem/Incident', 'Relates'];
SET VARIABLE duplicate_type  = 'Duplicate';
SET VARIABLE priorities      = ['Highest', 'High', 'Medium', 'Low', 'Lowest'];   -- highest first
-- a bug closed with one of these was not fixed
SET VARIABLE not_fixed       = ['Won''t Do', 'Duplicate', 'Cannot Reproduce', 'Declined'];
-- "now". AS_OF fixes it, so that the results for the mock data are the same on every day
SET VARIABLE as_of           = coalesce(try_cast(getenv('AS_OF') AS TIMESTAMPTZ), now());
-- the release that step 04 assumes to be late; unset: the oldest one that is not released
SET VARIABLE late_release    = nullif(getenv('LATE_RELEASE'), '');

SET TimeZone = 'UTC';
.mode box
.maxrows 200
.maxwidth 220
