/* a parser-blocking external script: runs before the body is parsed */
order.push("blocking:" + (document.body === null) + ":" + document.currentScript.src.split("/").pop());
