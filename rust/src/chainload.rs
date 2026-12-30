// SPDX-License-Identifier: GPL-2.0-or-later
#![deny(unsafe_op_in_unsafe_fn)]

use crate::c_size_t;
use crate::gpt;
use crate::nvme;
use crate::println;
use alloc::string::String;
use alloc::vec::Vec;
use base64::prelude::*;
use core::ffi::{c_char, c_int, c_void, CStr};
use ed25519_dalek::{pkcs8::DecodePublicKey, Verifier};
use fatfs::{FileSystem, FsOptions, Read, Seek, SeekFrom};
use rsa::signature::SignatureEncoding;
use rsa::{
    pkcs8::DecodePublicKey as RsaDecodePublicKey,
    sha2::{Digest, Sha512},
    Pkcs1v15Sign,
};
use uuid::Uuid;

#[derive(Debug)]
pub enum KeyType {
    Ed25519,
    RsaSha512,
}

impl KeyType {
    fn from(keytype: &str) -> Result<KeyType, Error> {
        match str::to_lowercase(keytype).as_ref() {
            "ed25519" => Ok(KeyType::Ed25519),
            "rsasha512" => Ok(KeyType::RsaSha512),
            _ => Err(Error::UnsupportedKeyType),
        }
    }
}

#[derive(Debug)]
pub enum Error {
    FATError(fatfs::Error<nvme::Error>),
    GPTError(gpt::Error<nvme::Error>),
    BadArgs(String),
    PartitionNotFound,
    BadEd25519Signature(ed25519_dalek::ed25519::Error),
    BadEd25519PublicKey(ed25519_dalek::pkcs8::spki::Error),
    RsaSignatureFileError(rsa::signature::Error),
    RsaPublicKeyError(rsa::pkcs8::spki::Error),
    BadRsaSignature(rsa::Error),
    BadPublicKeyUtf8EncodingError(alloc::string::FromUtf8Error),
    BadPublicKeyBase64EncodingError(base64::DecodeError),
    UnsupportedKeyType,
    Unknown,
}

impl From<rsa::pkcs8::spki::Error> for Error {
    fn from(err: rsa::pkcs8::spki::Error) -> Error {
        Error::RsaPublicKeyError(err)
    }
}

impl From<rsa::Error> for Error {
    fn from(err: rsa::Error) -> Error {
        Error::BadRsaSignature(err)
    }
}

impl From<rsa::signature::Error> for Error {
    fn from(err: rsa::signature::Error) -> Error {
        Error::RsaSignatureFileError(err)
    }
}

impl From<fatfs::Error<nvme::Error>> for Error {
    fn from(err: fatfs::Error<nvme::Error>) -> Error {
        Error::FATError(err)
    }
}

impl From<gpt::Error<nvme::Error>> for Error {
    fn from(err: gpt::Error<nvme::Error>) -> Error {
        Error::GPTError(err)
    }
}

impl From<alloc::string::FromUtf8Error> for Error {
    fn from(err: alloc::string::FromUtf8Error) -> Error {
        Error::BadPublicKeyUtf8EncodingError(err)
    }
}

impl From<base64::DecodeError> for Error {
    fn from(err: base64::DecodeError) -> Error {
        Error::BadPublicKeyBase64EncodingError(err)
    }
}

impl From<ed25519_dalek::ed25519::Error> for Error {
    fn from(err: ed25519_dalek::ed25519::Error) -> Error {
        Error::BadEd25519Signature(err)
    }
}

impl From<ed25519_dalek::pkcs8::spki::Error> for Error {
    fn from(err: ed25519_dalek::pkcs8::spki::Error) -> Error {
        Error::BadEd25519PublicKey(err)
    }
}

fn verify_signature(
    image_buf: &Vec<u8>,
    sig_buf: &[u8],
    pubkey_type: &KeyType,
    pubkey: &str,
) -> Result<(), Error> {
    match pubkey_type {
        KeyType::Ed25519 => verify_ed25519_signature(image_buf, sig_buf, pubkey)?,
        KeyType::RsaSha512 => verify_rsa_sha512_signature(image_buf, sig_buf, pubkey)?,
    };
    Ok(())
}

fn verify_ed25519_signature(
    image_buf: &Vec<u8>,
    sig_buf: &[u8],
    pubkey: &str,
) -> Result<(), Error> {
    let key = ed25519_dalek::VerifyingKey::from_public_key_pem(pubkey)?;
    let signature = ed25519_dalek::Signature::from_slice(sig_buf)?;
    key.verify(image_buf, &signature)?;
    Ok(())
}

fn verify_rsa_sha512_signature(
    image_buf: &Vec<u8>,
    sig_buf: &[u8],
    pubkey: &str,
) -> Result<(), Error> {
    let key = rsa::RsaPublicKey::from_public_key_pem(&pubkey)?;
    let signature = rsa::pkcs1v15::Signature::try_from(sig_buf)?;
    let scheme = Pkcs1v15Sign::new::<Sha512>();
    let hash = Sha512::digest(image_buf);
    key.verify(scheme, &hash, signature.to_bytes().as_ref())?;
    Ok(())
}

fn read_file(fs: &FileSystem<nvme::NVMEStorage>, path: &str) -> Result<Vec<u8>, Error> {
    println!("Reading: {}", path);
    let mut file = fs.root_dir().open_file(path)?;

    let size = file.seek(SeekFrom::End(0))? as usize;
    file.seek(SeekFrom::Start(0))?;

    println!("File size: {}", size);

    let mut buf: Vec<u8> = vec![0; size];
    let mut slice = &mut buf[..];
    while !slice.is_empty() {
        let read = file.read(slice)?;
        slice = &mut slice[read..];
    }
    println!("File read successfully");
    Ok(buf)
}

fn load_image(spec: &str) -> Result<Vec<u8>, Error> {
    println!("Chainloading {}", spec);

    let mut args = spec.split(';');

    let uuid = Uuid::parse_str(args.next().ok_or(Error::BadArgs("expected uuid".into()))?)
        .or(Err(Error::BadArgs("failed to parse uuid string".into())))?;
    let path = args
        .next()
        .ok_or(Error::BadArgs("expected storage device path".into()))?;

    let part = {
        let storage = nvme::NVMEStorage::new(1, 0);
        let mut pt = gpt::GPT::new(storage)?;

        //println!("Partitions:");
        //pt.dump();

        println!("Searching for partition UUID: {}", uuid);
        pt.find_by_partuuid(uuid)?.ok_or(Error::PartitionNotFound)?
    };

    let offset = part.get_starting_lba();

    println!("Partition offset: {}", offset);

    let storage = nvme::NVMEStorage::new(1, offset);
    let opts = FsOptions::new().update_accessed_date(false);

    let fs = FileSystem::new(storage, opts)?;

    let image_buf = read_file(&fs, &path)?;

    let enforce_secureboot = args.next();
    if enforce_secureboot.is_some() {
        if enforce_secureboot.ok_or(Error::BadArgs("should be impossible".into()))? != "secureboot"
        {
            return Err(Error::BadArgs(
                "expected the secureboot flag, instead found".into(),
            ));
        }
        let pubkey_type = KeyType::from(
            args.next()
                .ok_or(Error::BadArgs("expected to read secureboot keytype".into()))?,
        )?;
        let pubkey = String::from_utf8(BASE64_STANDARD.decode(args.next().ok_or(
            Error::BadArgs("expected to read secureboot public key".into()),
        )?)?)?;
        let sig_buf = read_file(&fs, format!("{path}.sig").as_ref())?;
        verify_signature(&image_buf, &sig_buf, &pubkey_type, &pubkey)?;
    }

    Ok(image_buf)
}

#[no_mangle]
pub unsafe extern "C" fn rust_load_image(
    raw_spec: *const c_char,
    image: *mut *mut c_void,
    size: *mut c_size_t,
) -> c_int {
    let spec = unsafe { CStr::from_ptr(raw_spec).to_str().unwrap() };

    match load_image(spec) {
        Ok(buf) => {
            unsafe {
                *size = buf.len();
                *image = buf.leak().as_mut_ptr() as *mut c_void;
            }
            0
        }
        Err(err) => {
            println!("Chainload failed: {:?}", err);
            -1
        }
    }
}
