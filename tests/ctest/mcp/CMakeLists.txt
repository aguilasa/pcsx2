# The MCP server layers below the tools depend on nothing but common and
# rapidjson, so they are compiled straight into the test instead of linking
# the whole emulator.
add_pcsx2_test(mcp_test
	http_server_tests.cpp
	mcp_server_tests.cpp
	${CMAKE_SOURCE_DIR}/pcsx2/MCP/HTTPServer.cpp
	${CMAKE_SOURCE_DIR}/pcsx2/MCP/HTTPServer.h
	${CMAKE_SOURCE_DIR}/pcsx2/MCP/MCPServer.cpp
	${CMAKE_SOURCE_DIR}/pcsx2/MCP/MCPServer.h
)

target_include_directories(mcp_test PRIVATE
	${CMAKE_SOURCE_DIR}/pcsx2
)

target_link_libraries(mcp_test PRIVATE
	common
	rapidjson
)

if(WIN32)
	target_link_libraries(mcp_test PRIVATE ws2_32.lib)
endif()
