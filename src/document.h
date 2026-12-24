#pragma once
// 文档读写模块：提供 UTF-8/BOM 文件的校验、原子读写与 UTF-8 到 UTF-16 转换。
#include <string>
#include <string_view>

namespace moying {
// 单个文档允许的最大字节数（4 MB）
inline constexpr unsigned maxDocumentBytes = 4 * 1024 * 1024;

// 内存中的文档数据及是否保留 UTF-8 BOM 标记
struct Document {
    std::string utf8;
    bool bom = false;
};

// 将合法 UTF-8 文本转换为 Windows UTF-16 宽字符串
std::wstring toWide(std::string_view utf8);
// 从磁盘读取并校验 UTF-8 文档（自动识别并剥离 BOM）
bool readDocument(const std::wstring& path, Document& out, std::wstring& error);
// 通过同目录临时文件 + Flush + Replace 原子写入文档，避免写入中断导致原文件损坏
bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error);
bool writeDocument(const std::wstring& path, const Document& data, std::wstring& error);
}
