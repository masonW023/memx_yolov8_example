cmake_minimum_required(VERSION 3.5)
project(MyQtProject)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Add -O3 optimization
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3")

find_package(Qt5 REQUIRED COMPONENTS Widgets)
find_package(OpenCV REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(FFMPEG REQUIRED libavcodec libavformat libavutil libswscale)

include_directories(
    ${OpenCV_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
)

file(GLOB local_src
    "*.c"
    "*.cpp"
)

set(HEADERS
    mxutil_gui_view.h
)

qt5_wrap_cpp(MOCS ${HEADERS})

add_executable(yolov8 ${local_src} ${MOCS})

target_link_libraries(yolov8
    Qt5::Widgets
    ${OpenCV_LIBS}
    ${FFMPEG_LIBRARIES}
    memx mx_accl rockchip_mpp rga
)
