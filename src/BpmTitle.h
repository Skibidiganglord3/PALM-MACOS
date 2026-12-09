#pragma once
#include <string>
#include <string_view>
#include <cctype>
#include <algorithm>
namespace ba {
// A title is a search hint only, never a detected BPM. Preserve UTF-8 and version labels.
inline std::string bpmTitle(std::string_view raw) {
 std::string text; text.reserve(std::min<size_t>(raw.size(),1024));
 bool space=true;
 for(unsigned char c:raw){if(text.size()>=1024)break;if(c<32||c==127||c=='_'){if(!space){text+=' ';space=true;}}else if(c==' '){if(!space){text+=' ';space=true;}}else{text+=char(c);space=false;}}
 if(!text.empty()&&text.back()==' ')text.pop_back();
 if(text.empty()||text.size()>1000)return {};
 std::string letters; bool meaningful=false;
 for(unsigned char c:text){if(c>=128){meaningful=true;letters+=char(c);}else if(std::isalpha(c)){meaningful=true;letters+=char(std::tolower(c));}}
 if(!meaningful||letters.size()<2)return {};
 for(auto generic:{"untitled","sansnom","sanstitre","unknown","unknownartist","unknowntrack","noname","audio","sample","samples","recording","enregistrement","track","piste","video","sound","son","export","render","download","file","fichier","newrecording","newaudio","voice","voicenote","memo","whatsappaudio","aud","rec","mixdown","audiotrack","mp","wav","mkv","mov","webm","m","flac"})if(letters==generic)return {};
 if(letters=="vid"||letters=="img"||letters=="dsc"||letters=="screenrecording"||letters=="screenrecord"||letters=="screen"||letters=="clip")return {};
 std::string compact;for(unsigned char c:text)if(c!='-'&&c!=' '&&c!='{'&&c!='}')compact+=char(c);
 if(compact.size()>=24&&std::all_of(compact.begin(),compact.end(),[](unsigned char c){return std::isxdigit(c)!=0;}))return {};
 return text;
}
}
