# Native PooriaDB adapter. Handles are integers and must be closed explicitly.
native pooriadb_open(path as Text) as Int.
native pooriadb_close(handle as Int) as Void.
native pooriadb_query(handle as Int, sql as Text, params as List[Any]) as List[Any].

function open(path as Text) as Int
  return pooriadb_open(path).
end
function close(handle as Int) as Void
  pooriadb_close(handle).
end
# Returns a list of rows, each row a list of scalar values. Also accepts DDL,
# DML and transaction statements; their engine-provided status rows are returned.
function query(handle as Int, sql as Text, params as List[Any]) as List[Any]
  return pooriadb_query(handle, sql, params).
end

# Execute a single statement when its status/result rows are not needed.
function execute(handle as Int, sql as Text, params as List[Any]) as Void
  pooriadb_query(handle, sql, params).
end
