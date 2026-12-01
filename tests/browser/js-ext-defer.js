/* a deferred external script: runs after the parse, before DOMContentLoaded */
order.push("defer:" + (document.getElementById("outer") !== null));
