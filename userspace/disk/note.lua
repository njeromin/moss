-- Add a line to notes.txt, with the date.
local text = table.concat(arg, " ")
if text == "" then
  io.stderr:write("usage: lua note.lua <text>\n")
  os.exit(1)
end
local file = assert(io.open("/notes.txt", "a"))
assert(file:write(os.date("%Y-%m-%d %H:%M:%S  "), text, "\n"))
assert(file:close())
